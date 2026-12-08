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
    bool restored = false;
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
        if (onReset) onReset(world, resets);
        return resetWorks;
    }
    Observation observe() const override { return world.observation; }
    std::shared_ptr<Snapshot> capture() override {
        ++captures;
        captureTicks.push_back(world.tick);
        return captureWorks ? std::make_shared<Saved>(*this, world) : nullptr;
    }
    bool restore(std::shared_ptr<Snapshot> const& snapshot) override {
        ++restores;
        auto* saved = dynamic_cast<Saved const*>(snapshot.get());
        if (!restoreWorks || saved == nullptr || &saved->owner != this) {
            return false;
        }
        world = saved->world;
        world.restored = true;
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
    std::function<void(World&, std::size_t)> onReset;
    World world;
    Observation initial;
    std::array<bool, 64> masks{};
    std::chrono::milliseconds stepTime{0};
    std::size_t snapshotBytes = sizeof(Saved);
    std::size_t live = 0, peak = 0;
    std::size_t captures = 0, restores = 0, resets = 0, ticks = 0;
    std::vector<std::uint32_t> captureTicks;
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
    // This simulator has one candidate, whose first fresh replay fails.
    // The remaining parent mask dies, so the frontier drains.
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
    CHECK(search.solution() == Route{{1, 2}});
    CHECK(search.stats().rejectedCandidates == 1);
    CHECK(twoRoutes.resets == 3 && twoRoutes.world.tick == 2 && twoRoutes.live == 0);
    CHECK(search.stats().bestProgress == 100.0f);
}

void parentMasksSurviveValidation() {
    Toy root{[](World& world, std::uint8_t mask) {
        world.observation.complete = world.restored || mask == 1;
    }};
    SearchSettings settings;
    settings.actionTicks = {1};
    Search rootSearch(root, settings);
    CHECK(run(rootSearch, 1) == SearchStatus::Solved);
    CHECK(rootSearch.solution() == Route{{1, 1}});
    CHECK(rootSearch.stats().rejectedCandidates == 1);
    CHECK(rootSearch.stats().dedupSkipped == 0 && rootSearch.stats().explored == 2);
    CHECK(root.resets == 3 && root.restores == 2 && root.live == 0);

    Toy deep{[](World& world, std::uint8_t mask) {
        auto& obs = world.observation;
        obs.progress = 25.0f * static_cast<float>(world.tick);
        if (world.tick <= 2) {
            obs.alive = mask == (world.tick == 1 ? 1 : 0);
        } else {
            obs.complete = world.restored || mask == 1;
        }
    }};
    Search deepSearch(deep, settings);
    CHECK(run(deepSearch, 1) == SearchStatus::Solved);
    CHECK(deepSearch.solution() == Route{{1, 1}, {0, 1}, {1, 1}});
    CHECK(deepSearch.stats().rejectedCandidates == 1);
    CHECK(deepSearch.stats().memoryBytes == deepSearch.solution().capacity() * sizeof(Action));
    CHECK(deep.live == 0);
}

Toy stableInvalid(std::uint32_t completionTick) {
    return Toy{[completionTick](World& world, std::uint8_t) {
        world.observation.progress = 100.0f * static_cast<float>(world.tick) /
            static_cast<float>(completionTick);
        world.observation.complete = world.restored && world.tick == completionTick;
    }};
}

void canonicalRejectedRoutes() {
    auto sim = stableInvalid(3);
    SearchSettings settings;
    settings.actionTicks = {1, 2, 3};
    settings.maxRunTicks = 3;
    Search search(sim, settings);
    CHECK(run(search, 1) == SearchStatus::Exhausted);
    CHECK(search.stats().rejectedCandidates == 8); // All three-tick binary routes.
    CHECK(search.stats().dedupSkipped > 0); // Different action partitions, same route.
    CHECK(search.stats().explored > search.stats().rejectedCandidates);
    CHECK(sim.resets == 9 && sim.live == 0);
    CHECK(search.stats().memoryBytes == 0);
    CHECK(search.stats().peakMemoryBytes <= settings.maxMemoryBytes);

    auto same = stableInvalid(3);
    Search unsliced(same, settings);
    CHECK(run(unsliced) == search.status());
    CHECK(unsliced.stats().simulatedTicks == search.stats().simulatedTicks);
    CHECK(unsliced.stats().rejectedCandidates == search.stats().rejectedCandidates);
    CHECK(unsliced.stats().dedupSkipped == search.stats().dedupSkipped);

    settings.maxRejectedRoutes = 2;
    auto capped = stableInvalid(3);
    Search routeLimited(capped, settings);
    CHECK(run(routeLimited, 1) == SearchStatus::BudgetExceeded);
    CHECK(routeLimited.stats().rejectedCandidates == 3);
    CHECK(capped.live == 0 && routeLimited.stats().memoryBytes == 0);

    settings.maxRejectedRoutes = 256;
    settings.maxMemoryBytes = search.stats().peakMemoryBytes - 1;
    auto expensive = stableInvalid(3);
    Search memoryLimited(expensive, settings);
    CHECK(run(memoryLimited, 1) == SearchStatus::BudgetExceeded);
    CHECK(memoryLimited.stats().peakMemoryBytes <= settings.maxMemoryBytes);
    CHECK(expensive.live == 0 && memoryLimited.stats().memoryBytes == 0);
}

void validationFailureBound() {
    auto sim = stableInvalid(6);
    SearchSettings settings;
    settings.actionTicks = {1};
    settings.maxRunTicks = 6;
    settings.maxValidationFailures = 8;
    Search search(sim, settings);
    CHECK(run(search, 1) == SearchStatus::ValidationFailed);
    CHECK(search.stats().rejectedCandidates == 8);
    CHECK(sim.resets == 9 && sim.ticks < 500);
    CHECK(sim.live == 0 && search.stats().memoryBytes == 0);

    Toy empty{[](World&, std::uint8_t) { CHECK(false); }};
    empty.onReset = [](World& world, std::size_t resets) {
        world.observation.complete = resets == 1;
    };
    Search emptySearch(empty);
    CHECK(run(emptySearch, 1) == SearchStatus::ValidationFailed);
    CHECK(emptySearch.stats().rejectedCandidates == 1);
    CHECK(empty.resets == 2 && empty.ticks == 0 && empty.captures == 0);
    CHECK(emptySearch.stats().memoryBytes == 0);
}

void prefixReplayAndBudgets() {
    SearchSettings settings;
    settings.prefixReplay = true;
    settings.actionTicks = {1, 2, 4};
    settings.maxRunTicks = 6;
    auto sim = exact({1, 1, 1, 0, 0, 1});
    sim.captureWorks = false;
    sim.restoreWorks = false;
    Search search(sim, settings);
    CHECK(run(search, 1) == SearchStatus::Solved);
    CHECK(search.solution() == Route{{1, 3}, {0, 2}, {1, 1}});
    CHECK(sim.captures == 0 && sim.restores == 0 && sim.resets > 2);
    CHECK(search.stats().liveSnapshots == 0 && search.stats().peakSnapshots == 0);
    CHECK(search.stats().simulatedTicks == sim.ticks);
    CHECK(search.stats().memoryBytes == search.solution().capacity() * sizeof(Action));

    auto same = exact({1, 1, 1, 0, 0, 1});
    Search unsliced(same, settings);
    CHECK(run(unsliced) == SearchStatus::Solved);
    CHECK(unsliced.solution() == search.solution());
    CHECK(unsliced.stats().simulatedTicks == search.stats().simulatedTicks);

    Toy resetOnly{[](World& world, std::uint8_t mask) {
        world.observation.complete = !world.restored && mask == 0;
    }};
    Search rootReset(resetOnly, settings);
    CHECK(run(rootReset, 1) == SearchStatus::Solved);
    CHECK(rootReset.solution() == Route{{0, 1}});
    CHECK(resetOnly.resets == 3 && resetOnly.captures == 0 && resetOnly.restores == 0);

    Toy alternative{[](World& world, std::uint8_t) { world.observation.complete = true; }};
    alternative.mismatch = true;
    Search recovered(alternative, settings);
    CHECK(run(recovered, 1) == SearchStatus::Solved);
    CHECK(recovered.solution() == Route{{1, 1}});
    CHECK(recovered.stats().rejectedCandidates == 1);
    CHECK(recovered.stats().prefixFailures == 0 && recovered.stats().explored == 2);
    CHECK(alternative.captures == 0 && alternative.restores == 0);

    settings.actionTicks = {1};
    settings.maxSnapshots = 1;
    auto pruned = exact({0, 1});
    Search stateLimited(pruned, settings);
    CHECK(run(stateLimited, 1) == SearchStatus::BudgetExceeded);
    CHECK(pruned.captures == 0 && pruned.restores == 0);
    CHECK(stateLimited.stats().memoryBytes == 0);
    settings.maxSnapshots = 2;
    auto retained = exact({0, 1});
    Search stateEnough(retained, settings);
    CHECK(run(stateEnough, 1) == SearchStatus::Solved);
    CHECK(stateEnough.solution() == Route{{0, 1}, {1, 1}});
    settings.maxSnapshots = 256;
    settings.maxSimTicks = 8;
    auto fits = exact({1, 1});
    Search enough(fits, settings);
    CHECK(run(enough, 1) == SearchStatus::Solved);
    CHECK(fits.ticks == 8 && enough.stats().simulatedTicks == 8);
    settings.maxSimTicks = 7;
    auto limited = exact({1, 1});
    Search tickLimited(limited, settings);
    CHECK(run(tickLimited, 1) == SearchStatus::BudgetExceeded);
    CHECK(limited.ticks <= 7 && tickLimited.stats().memoryBytes == 0);

    settings.maxSimTicks = 250'000;
    settings.actionTicks = {1, 8};
    settings.maxRunTicks = 12;
    const auto longer = [] {
        return Toy{[](World& world, std::uint8_t mask) {
            world.observation.alive = mask == (world.tick <= 8 ? 1 : 0);
            world.observation.progress = 8.0f * static_cast<float>(world.tick);
            world.observation.complete = world.observation.alive && world.tick == 12;
        }};
    };
    auto cancelledSim = longer();
    Search cancelled(cancelledSim, settings);
    for (int i = 0; i != 500 && cancelledSim.world.tick != 8; ++i) {
        cancelled.pump(1u);
    }
    CHECK(cancelledSim.world.tick == 8 && active(cancelled.status()));
    const auto beforeReset = cancelledSim.resets;
    for (int i = 0; i != 500 && cancelledSim.resets == beforeReset; ++i) {
        cancelled.pump(1u);
    }
    CHECK(cancelledSim.resets > beforeReset && cancelledSim.world.tick == 1);
    const auto ticks = cancelledSim.ticks;
    cancelled.cancel();
    CHECK(cancelled.pump(100u) == SearchStatus::Cancelled);
    CHECK(cancelledSim.ticks == ticks && cancelled.stats().memoryBytes == 0);

    auto slow = longer();
    Search sliced(slow, settings);
    for (int i = 0; i != 500 && slow.world.tick != 8; ++i) {
        sliced.pump(1u);
    }
    const auto resets = slow.resets;
    for (int i = 0; i != 500 && slow.resets == resets; ++i) {
        sliced.pump(1u);
    }
    CHECK(slow.world.tick == 1 && active(sliced.status()));
    slow.stepTime = 8ms;
    const auto before = slow.ticks;
    CHECK(sliced.pump(2ms) == SearchStatus::Running);
    CHECK(slow.ticks == before + 1 && slow.world.tick == 2);
    sliced.cancel();
    CHECK(sliced.stats().memoryBytes == 0);

    auto timeout = longer();
    settings.maxWallTime = 100ms;
    Search wallLimited(timeout, settings);
    for (int i = 0; i != 500 && timeout.world.tick != 8; ++i) {
        wallLimited.pump(1u);
    }
    const auto timeoutResets = timeout.resets;
    for (int i = 0; i != 500 && timeout.resets == timeoutResets; ++i) {
        wallLimited.pump(1u);
    }
    CHECK(timeout.world.tick == 1 && active(wallLimited.status()));
    timeout.stepTime = 150ms;
    const auto timeoutTicks = timeout.ticks;
    CHECK(wallLimited.pump(500ms) == SearchStatus::BudgetExceeded);
    CHECK(timeout.ticks == timeoutTicks + 1 && wallLimited.stats().memoryBytes == 0);
}

void emptyCourseNeedsNoInput() {
    Toy empty{[](World& world, std::uint8_t) {
        world.observation.progress = 100.0f * static_cast<float>(world.tick) / 439.0f;
        world.observation.complete = world.tick == 439;
    }};
    SearchSettings settings;
    settings.prefixReplay = true;
    settings.repairWarmStart = true;
    settings.maxRunTicks = 439;
    Search search(empty, settings);
    CHECK(run(search) == SearchStatus::Solved);
    CHECK(search.solution() == Route{{0, 439}});
    CHECK(search.stats().explored == 0);
    std::cout << "Empty course: explored " << search.stats().explored
              << ", ticks " << search.stats().simulatedTicks << '\n';
}

void deathGuidedLookahead() {
    const auto course = [] {
        return exact({0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0});
    };
    const Route expected{{0, 3}, {1, 1}, {0, 4}, {1, 1}, {0, 4}, {1, 1}, {0, 2}};
    SearchSettings settings;
    settings.prefixReplay = true;
    settings.maxRunTicks = 16;

    auto baselineSim = course();
    settings.deathGuidance = false;
    Search baseline(baselineSim, settings);
    CHECK(run(baseline) == SearchStatus::Solved);
    CHECK(baseline.solution() == expected);

    auto guidedSim = course();
    settings.deathGuidance = true;
    Search guided(guidedSim, settings);
    CHECK(run(guided) == SearchStatus::Solved);
    CHECK(guided.solution() == expected);
    CHECK(guided.stats().explored < baseline.stats().explored);
    CHECK(guided.stats().simulatedTicks == guidedSim.ticks);
    std::cout << "Death-guided triple-obstacle course: explored "
              << baseline.stats().explored << " -> " << guided.stats().explored
              << ", ticks " << baseline.stats().simulatedTicks << " -> "
              << guided.stats().simulatedTicks << '\n';

    // Guidance is mask-based, not cube-specific: the same local survival
    // policy must work for every reported player mode and independent controls.
    settings.maxRunTicks = 4;
    for (std::uint8_t mode = 0; mode != 8; ++mode) {
        auto sim = exact({0, 1, 0, 1});
        sim.initial.mode = mode;
        Search search(sim, settings);
        CHECK(run(search) == SearchStatus::Solved);
        CHECK(search.solution() == Route{{0, 1}, {1, 1}, {0, 1}, {1, 1}});
    }
    for (const auto platformer : {false, true}) {
        auto sim = exact({0, 1, 0, 1});
        settings.platformer = platformer;
        settings.twoPlayer = true;
        Search search(sim, settings);
        CHECK(run(search) == SearchStatus::Solved);
        CHECK(search.solution() == Route{{0, 1}, {1, 1}, {0, 1}, {1, 1}});
    }
}

void repairStagnationAndFanoutBounds() {
    Toy stationary{[](World& world, std::uint8_t) {
        world.observation.progress = 0;
        world.observation.x = 0;
    }};
    SearchSettings settings;
    settings.prefixReplay = true;
    settings.repairWarmStart = true;
    settings.platformer = true;
    settings.twoPlayer = true;
    settings.maxRepairAttempts = 0;
    settings.maxRunTicks = 1000;
    settings.maxSimTicks = 1000;
    Search stalled(stationary, settings);
    for (int i = 0; i < 400 && stationary.resets < 2; ++i) stalled.pump(std::size_t{1});
    std::cout << "Stationary repair: resets " << stationary.resets << ", ticks " << stationary.ticks
              << ", status " << static_cast<int>(stalled.status()) << '\n';
    CHECK(stationary.resets >= 2);
    CHECK(stationary.ticks <= 241);

    Toy fatal{[](World& world, std::uint8_t) { world.observation.alive = false; }};
    settings.maxRepairAttempts = 4;
    settings.maxRunTicks = 100;
    Search bounded(fatal, settings);
    for (int i = 0; i < 200 && fatal.resets < 6; ++i) bounded.pump(std::size_t{1});
    std::cout << "Dual repair fan-out: resets " << fatal.resets << ", ticks " << fatal.ticks
              << ", explored " << bounded.stats().explored << '\n';
    CHECK(fatal.resets >= 6); // Initial + four repairs + the ordinary beam reset.
    CHECK(fatal.ticks <= 6);
    CHECK(bounded.stats().explored <= 5);
    CHECK(bounded.stats().peakMemoryBytes <= settings.maxMemoryBytes);
    bounded.cancel();
    CHECK(bounded.stats().memoryBytes == 0);
}

void bestRepairPrefixSurvivesRepairExit() {
    Toy sim{[](World& world, std::uint8_t mask) {
        world.observation.progress = static_cast<float>(world.tick);
        world.observation.alive = mask == 0 && world.tick < 12;
    }};
    SearchSettings settings;
    settings.repairWarmStart = true;
    settings.hillClimb = false;
    settings.maxRepairAttempts = 0;
    settings.maxRunTicks = 30;
    Search search(sim, settings);
    for (int i = 0; i < 40 && search.stats().repairActive; ++i) search.pump(std::size_t{1});
    CHECK(!search.stats().repairActive);
    CHECK(search.bestRoute() == Route{{0, 12}});
    search.cancel();
}

void repairContinuesPast8192Ticks() {
    Toy sim{[](World& world, std::uint8_t mask) {
        auto& obs = world.observation;
        if (world.tick == 8268 && mask == 1) world.decoy = true;
        obs.progress = 100.0f * static_cast<float>(world.tick) / 8500.0f;
        obs.alive = world.tick < 8300 || (world.decoy && world.tick <= 8500);
        obs.complete = world.tick == 8500 && world.decoy;
    }};
    SearchSettings settings;
    settings.repairWarmStart = true;
    settings.hillClimb = false;
    settings.maxRepairAttempts = 64;
    settings.maxRepairPrefixTicks = 32768;
    settings.maxRunTicks = 9000;
    settings.maxSimTicks = 100000;
    Search search(sim, settings);
    CHECK(run(search) == SearchStatus::Solved);
    CHECK(sim.captures > 0);
    CHECK(search.stats().repairAttempts == 1);
    CHECK(search.solution() == Route{{0, 8267}, {1, 32}, {0, 201}});
}

void cubeLongJumpEscalation() {
    Toy sim{[](World& world, std::uint8_t mask) {
        auto& obs = world.observation;
        if (world.tick == 1000 && mask == 1) world.decoy = true;
        obs.progress = 100.0f * static_cast<float>(world.tick) / 1200.0f;
        obs.alive = world.tick < 1200 || world.decoy;
        obs.complete = world.tick == 1200 && world.decoy;
    }};
    SearchSettings settings;
    settings.repairWarmStart = true;
    settings.hillClimb = false;
    settings.maxRepairAttempts = 128;
    settings.maxRunTicks = 1200;
    Search search(sim, settings);
    CHECK(run(search) == SearchStatus::Solved);
    CHECK(search.stats().repairAttempts <= 96);
    std::uint32_t cursor = 0;
    bool pressed = false;
    for (auto const& action : search.solution()) {
        if (cursor <= 999 && cursor + action.ticks > 999 && (action.mask & 1)) pressed = true;
        cursor += action.ticks;
    }
    CHECK(cursor == 1200 && pressed);
}

void ballLongFlipEscalation() {
    Toy sim{[](World& world, std::uint8_t mask) {
        auto& obs = world.observation;
        obs.mode = 2;
        if (world.tick == 944 && mask == 1) world.decoy = true;
        obs.progress = 100.0f * static_cast<float>(world.tick) / 1200.0f;
        obs.alive = world.tick < 1200 || world.decoy;
        obs.complete = world.tick == 1200 && world.decoy;
    }};
    sim.initial.mode = 2;
    SearchSettings settings;
    settings.repairWarmStart = true;
    settings.hillClimb = false;
    settings.maxRepairAttempts = 128;
    settings.maxRunTicks = 1200;
    Search search(sim, settings);
    CHECK(run(search) == SearchStatus::Solved);
    CHECK(search.stats().repairAttempts <= 96);
    CHECK(search.solution() == Route{{0, 943}, {1, 1}, {0, 256}});
}

void ballOrbActivationLongFlip() {
    Toy sim{[](World& world, std::uint8_t mask) {
        auto& obs = world.observation;
        obs.mode = 2;
        obs.ringTouch = world.tick == 100;
        if (world.tick == 100 && mask == 1) world.decoy = true;
        if (world.tick == 888 && mask == 1) obs.stateKey = 1;
        obs.progress = 100.0f * static_cast<float>(world.tick) / 1600.0f;
        obs.alive = world.decoy
            ? (world.tick < 1400 || obs.stateKey != 0)
            : world.tick < 300;
        obs.complete = world.tick == 1600 && world.decoy && obs.stateKey != 0;
    }};
    sim.initial.mode = 2;
    sim.initial.nextOrbX = 100.f;
    SearchSettings settings;
    settings.repairWarmStart = true;
    settings.hillClimb = false;
    settings.maxRepairAttempts = 192;
    settings.maxRunTicks = 1600;
    settings.seedRoute = Route{{0, 1600}};
    Search search(sim, settings);
    CHECK(run(search) == SearchStatus::Solved);
    CHECK(search.stats().repairAttempts <= 192);
    std::uint32_t cursor = 0;
    bool activatedOrb = false;
    bool flippedAtWall = false;
    for (auto const& action : search.solution()) {
        if (cursor <= 99 && cursor + action.ticks > 99 && (action.mask & 1)) activatedOrb = true;
        if (cursor <= 887 && cursor + action.ticks > 887 && (action.mask & 1)) flippedAtWall = true;
        cursor += action.ticks;
    }
    CHECK(cursor == 1600 && activatedOrb && flippedAtWall);
}

void ballOrbAvoidance() {
    Toy sim{[](World& world, std::uint8_t mask) {
        auto& obs = world.observation;
        obs.mode = 2;
        obs.ringTouch = world.tick == 100;
        if (world.tick == 100 && mask == 1) world.decoy = true;
        obs.progress = 100.0f * static_cast<float>(world.tick) / 1200.0f;
        obs.alive = world.tick < 300 || !world.decoy;
        obs.complete = world.tick == 1200 && !world.decoy;
    }};
    sim.initial.mode = 2;
    sim.initial.nextOrbX = 100.f;
    SearchSettings settings;
    settings.repairWarmStart = true;
    settings.hillClimb = false;
    settings.maxRepairAttempts = 64;
    settings.maxRunTicks = 1200;
    settings.seedRoute = Route{{1, 1200}};
    Search search(sim, settings);
    CHECK(run(search) == SearchStatus::Solved);
    CHECK(search.stats().repairAttempts <= 64);
    std::uint32_t cursor = 0;
    bool releasedAtOrb = false;
    for (auto const& action : search.solution()) {
        if (cursor <= 99 && cursor + action.ticks > 99 && action.mask == 0) releasedAtOrb = true;
        cursor += action.ticks;
    }
    CHECK(cursor == 1200 && releasedAtOrb);
}

void ballOrbEarlyHold() {
    Toy sim{[](World& world, std::uint8_t mask) {
        auto& obs = world.observation;
        obs.mode = 2;
        obs.ringTouch = world.tick == 100;
        if (world.tick == 70 && mask == 1) world.decoy = true;
        if (world.tick == 100 && mask == 1 && world.decoy) obs.stateKey = 1;
        obs.progress = 100.0f * static_cast<float>(world.tick) / 1200.0f;
        obs.alive = world.tick < 300 || obs.stateKey != 0;
        obs.complete = world.tick == 1200 && obs.stateKey != 0;
    }};
    sim.initial.mode = 2;
    sim.initial.nextOrbX = 100.f;
    SearchSettings settings;
    settings.repairWarmStart = true;
    settings.hillClimb = false;
    settings.maxRepairAttempts = 64;
    settings.maxRunTicks = 1200;
    Search search(sim, settings);
    CHECK(run(search) == SearchStatus::Solved);
    CHECK(search.stats().repairAttempts <= 64);
    std::uint32_t cursor = 0;
    bool early = false, activated = false;
    for (auto const& action : search.solution()) {
        if (cursor <= 69 && cursor + action.ticks > 69 && (action.mask & 1)) early = true;
        if (cursor <= 99 && cursor + action.ticks > 99 && (action.mask & 1)) activated = true;
        cursor += action.ticks;
    }
    CHECK(cursor == 1200 && early && activated);
}

void ballOrbAvoidancePair() {
    Toy sim{[](World& world, std::uint8_t mask) {
        auto& obs = world.observation;
        obs.mode = 2;
        obs.ringTouch = world.tick == 100;
        if (world.tick == 100 && mask == 1) world.decoy = true;
        if (world.tick == 200 && mask == 1) obs.stateKey = 1;
        obs.progress = 100.0f * static_cast<float>(world.tick) / 1200.0f;
        obs.alive = world.tick < 300 || (!world.decoy && obs.stateKey != 0);
        obs.complete = world.tick == 1200 && !world.decoy && obs.stateKey != 0;
    }};
    sim.initial.mode = 2;
    sim.initial.nextOrbX = 100.f;
    SearchSettings settings;
    settings.repairWarmStart = true;
    settings.hillClimb = false;
    settings.maxRepairAttempts = 128;
    settings.maxRunTicks = 1200;
    settings.seedRoute = Route{{1, 1200}};
    settings.onRepairProbe = [](RepairProbe const& probe) {
        if (probe.attempt >= 45 && probe.attempt <= 85) {
            std::cout << "pairProbe " << probe.attempt << " edit " << probe.editTick
                      << '/' << probe.editRun << '/' << static_cast<int>(probe.editMask)
                      << " survived " << probe.survivedTick << " best " << probe.bestTick
                      << " complete " << probe.complete << '\n';
        }
    };
    Search search(sim, settings);
    const auto status = run(search);
    std::cout << "Orb pair status " << static_cast<int>(status)
              << ", attempts " << search.stats().repairAttempts << ", route:";
    for (auto const& action : search.solution()) {
        std::cout << ' ' << static_cast<int>(action.mask) << '/' << action.ticks;
    }
    std::cout << '\n';
    CHECK(status == SearchStatus::Solved);
    CHECK(search.stats().repairAttempts <= 128);
    std::uint32_t cursor = 0;
    bool releasedAtOrb = false;
    bool flippedAtWall = false;
    for (auto const& action : search.solution()) {
        if (cursor <= 99 && cursor + action.ticks > 99 && action.mask == 0) releasedAtOrb = true;
        if (cursor <= 199 && cursor + action.ticks > 199 && (action.mask & 1)) flippedAtWall = true;
        cursor += action.ticks;
    }
    CHECK(cursor == 1200 && releasedAtOrb && flippedAtWall);
}

void hillStartsFromRepairPrefix() {
    Toy sim{[](World& world, std::uint8_t mask) {
        world.observation.progress = static_cast<float>(world.tick);
        world.observation.alive = mask == 0 && world.tick < 12;
    }};
    SearchSettings settings;
    settings.repairWarmStart = true;
    settings.hillClimb = true;
    settings.hillFromRepair = true;
    settings.maxRepairAttempts = 0;
    settings.maxRunTicks = 20;
    Search search(sim, settings);
    for (int i = 0; i < 200 && active(search.status()) && sim.captureTicks.empty(); ++i) {
        search.pump(std::size_t{64});
    }
    CHECK(!sim.captureTicks.empty());
    CHECK(sim.captureTicks.back() == 11); // Live tick before the repair death, never zero.
    search.cancel();
}

void repairBacktracksPreserveDeepestRoute() {
    Toy sim{[](World& world, std::uint8_t mask) {
        world.observation.mode = 2;
        // The later failed attempt leaves an orb contact beyond the restored
        // 100-tick prefix. Rollback must restore/clamp that anchor, not read
        // past repairFrames_ while generating the next repairs.
        world.observation.ringTouch = world.tick == 250;
        world.observation.progress = static_cast<float>(world.tick);
        world.observation.alive = world.tick < 100 ||
            (world.tick == 100 && mask == 1) ||
            (world.tick > 100 && world.tick < 250);
    }};
    sim.initial.mode = 2;
    sim.initial.nextOrbX = 250.f;
    SearchSettings settings;
    settings.repairWarmStart = true;
    settings.hillClimb = false;
    settings.maxRunTicks = 300;
    Search search(sim, settings);
    for (int i = 0; i < 20000 && active(search.status()) &&
         search.stats().repairBacktracks == 0; ++i) {
        search.pump(std::size_t{64});
    }
    CHECK(search.stats().repairBacktracks == 1);
    CHECK(search.stats().repairBestTick == 100);
    std::uint32_t bestTicks = 0;
    for (auto const& action : search.bestRoute()) bestTicks += action.ticks;
    CHECK(bestTicks == 250); // The working prefix rolled back, the chunk seed did not.
    search.cancel();
}

void repairRepeatedOutcomeSkipsCheckpoint() {
    Toy sim{[](World& world, std::uint8_t mask) {
        world.observation.progress = static_cast<float>(world.tick);
        world.observation.alive = world.tick < 100 ||
            (world.tick == 100 && mask == 1) ||
            (world.tick > 100 && world.tick < 200) ||
            (world.tick == 200 && mask == 1) ||
            (world.tick > 200 && world.tick < 250);
    }};
    SearchSettings settings;
    settings.repairWarmStart = true;
    settings.hillClimb = false;
    settings.maxRunTicks = 300;
    Search search(sim, settings);
    for (int i = 0; i < 40000 && active(search.status()) &&
         search.stats().repairBacktracks < 2; ++i) {
        search.pump(std::size_t{64});
    }
    CHECK(search.stats().repairBacktracks == 2);
    CHECK(search.stats().repairBestTick == 100); // The second 250 rollback skips the 200 checkpoint.
    std::uint32_t bestTicks = 0;
    for (auto const& action : search.bestRoute()) bestTicks += action.ticks;
    CHECK(bestTicks == 250);
    search.cancel();
}

void ballLandingHoldRepair() {
    Toy sim{[](World& world, std::uint8_t mask) {
        auto& obs = world.observation;
        obs.mode = 2;
        obs.grounded = world.tick >= 130 && world.tick <= 133;
        // Only a press already held before the landing is accepted. A tap on
        // the landing tick itself reproduces the buffered-input failure.
        if (world.tick == 130 && mask == 1 && world.held == 1) world.decoy = true;
        obs.progress = 100.0f * static_cast<float>(world.tick) / 300.0f;
        obs.alive = world.tick < 300 || world.decoy;
        obs.complete = world.tick == 300 && world.decoy;
    }};
    sim.initial.mode = 2;
    SearchSettings settings;
    settings.repairWarmStart = true;
    settings.hillClimb = false;
    settings.maxRepairAttempts = 64;
    settings.maxRunTicks = 300;
    Search search(sim, settings);
    CHECK(run(search) == SearchStatus::Solved);
    // The winning edit is after the snapshot at tick 108, so completion first
    // uses the fast path and then requires a clean full-prefix confirmation.
    CHECK(sim.captures > 0 && sim.restores > 0);
    CHECK(search.stats().repairAttempts == 50); // Classic repairs first, contact escalation after 48 misses.
    CHECK(search.solution() == Route{{0, 128}, {1, 3}, {0, 169}});
}

void ballLandingTapRepair() {
    Toy sim{[](World& world, std::uint8_t mask) {
        auto& obs = world.observation;
        obs.mode = 2;
        obs.grounded = world.tick >= 130 && world.tick <= 133;
        if (world.tick == 130 && mask == 1 && world.held == 0) world.decoy = true;
        // A hold through this contact must not count as the required tap.
        if (world.tick == 131 && mask == 1) world.decoy = false;
        obs.progress = 100.0f * static_cast<float>(world.tick) / 300.0f;
        obs.alive = world.tick < 300 || world.decoy;
        obs.complete = world.tick == 300 && world.decoy;
    }};
    sim.initial.mode = 2;
    SearchSettings settings;
    settings.repairWarmStart = true;
    settings.hillClimb = false;
    settings.maxRepairAttempts = 64;
    settings.maxRunTicks = 300;
    Search search(sim, settings);
    CHECK(run(search) == SearchStatus::Solved);
    CHECK(sim.captures > 0 && sim.restores > 0);
    CHECK(search.stats().repairAttempts == 56); // Seven holds, then the first tap.
    CHECK(search.solution() == Route{{0, 129}, {1, 1}, {0, 170}});
}

void orbPriorityOrder() {
    const auto makeSim = [] {
        auto sim = exact({1, 1});
        sim.initial.ringNear = true;
        return sim;
    };
    SearchSettings settings;
    settings.maxRunTicks = 2;

    auto prioritySim = makeSim();
    Search priority(prioritySim, settings);
    CHECK(run(priority) == SearchStatus::Solved);
    CHECK(priority.solution() == Route{{1, 2}});
    CHECK(priority.stats().explored == 1); // Interaction branch completes first.

    auto baselineSim = exact({1, 1});
    baselineSim.initial.ringNear = false;
    Search baseline(baselineSim, settings);
    CHECK(run(baseline) == SearchStatus::Solved);
    CHECK(baseline.solution() == Route{{1, 2}});
    CHECK(baseline.stats().explored > priority.stats().explored);
    std::cout << "Orb priority order: explored " << baseline.stats().explored
              << " -> " << priority.stats().explored << '\n';
}

void nondeterministicPrefixFailures() {
    SearchSettings settings;
    settings.prefixReplay = true;
    settings.actionTicks = {1};
    settings.maxRunTicks = 3;
    settings.maxValidationFailures = 2;
    Toy unstable{[](World& world, std::uint8_t) {
        world.observation.alive = !world.decoy;
        world.observation.progress = 50;
    }};
    unstable.onReset = [](World& world, std::size_t resets) { world.decoy = resets > 3; };
    Search search(unstable, settings);
    CHECK(run(search, 1) == SearchStatus::ValidationFailed);
    CHECK(search.stats().prefixFailures == 2 && search.stats().rejectedCandidates == 0);
    CHECK(unstable.captures == 0 && unstable.restores == 0 && unstable.ticks == 4);
    CHECK(search.stats().memoryBytes == 0);

    Toy premature{[](World& world, std::uint8_t) {
        world.observation.complete = world.decoy;
        world.observation.progress = 50;
    }};
    premature.onReset = unstable.onReset;
    Search completedPrefix(premature, settings);
    CHECK(run(completedPrefix, 1) == SearchStatus::ValidationFailed);
    CHECK(completedPrefix.stats().prefixFailures == 2);
    CHECK(completedPrefix.stats().rejectedCandidates == 0 && completedPrefix.solution().empty());

    Toy invalidRoot{[](World&, std::uint8_t) { CHECK(false); }};
    invalidRoot.onReset = [](World& world, std::size_t resets) {
        world.observation.alive = resets == 1;
    };
    Search changedReset(invalidRoot, settings);
    CHECK(run(changedReset, 1) == SearchStatus::ValidationFailed);
    CHECK(changedReset.stats().prefixFailures == 2 && invalidRoot.ticks == 0);

    auto mismatched = exact({1, 0});
    mismatched.mismatch = true;
    Search candidate(mismatched, settings);
    CHECK(run(candidate, 1) == SearchStatus::Exhausted);
    CHECK(candidate.stats().rejectedCandidates == 1);
    CHECK(candidate.stats().prefixFailures == 0 && mismatched.captures == 0);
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
    parentMasksSurviveValidation();
    canonicalRejectedRoutes();
    validationFailureBound();
    prefixReplayAndBudgets();
    emptyCourseNeedsNoInput();
    deathGuidedLookahead();
    repairStagnationAndFanoutBounds();
    bestRepairPrefixSurvivesRepairExit();
    repairContinuesPast8192Ticks();
    cubeLongJumpEscalation();
    ballLongFlipEscalation();
    ballOrbActivationLongFlip();
    ballOrbAvoidance();
    ballOrbEarlyHold();
    ballOrbAvoidancePair();
    hillStartsFromRepairPrefix();
    repairBacktracksPreserveDeepestRoute();
    repairRepeatedOutcomeSkipsCheckpoint();
    ballLandingHoldRepair();
    ballLandingTapRepair();
    orbPriorityOrder();
    nondeterministicPrefixFailures();
    std::cout << "All Route Pilot search tests passed\n";
}
