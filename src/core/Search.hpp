#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace pilot {

struct Observation {
    bool alive = true;
    bool complete = false;
    float progress = 0; // Percent, [0, 100]. Used only to order the search.
    double x = 0, y = 0, vx = 0, vy = 0;
    std::uint64_t stateKey = 0; // Optional deterministic ordering hint, never state identity.
    std::uint8_t mode = 0;
    std::uint8_t heldMask = 0; // Live hold mask, for search-state diversity.
    bool grounded = false;
    bool ringNear = false; // A ring is in activation range; try interaction first.
    bool padNear = false; // A pad is in activation range; try its trajectory first.
    bool ringTouch = false; // Native m_touchedRing this tick: exact contact anchor.
    bool padTouch = false; // Native m_touchedPad this tick: exact contact anchor.
    float nextPadX = -1.f, nextPadY = 0.f; // Nearest pad ahead (exact repair anchor).
    float nextOrbX = -1.f, nextOrbY = 0.f; // Nearest orb ahead (exact repair anchor).
    float hazardY = 0.f; // Center Y of the hazard that produced hazardDist.
    bool upsideDown = false; // Gravity is inverted for player 1.
    double killerX = 0, killerY = 0; // Position of killerId when reported.
    float hazardDist = 1000.f; // Nearest hazard distance, for flying-mode safety ordering.
    std::uint32_t deathTick = 0; // Exact native tick of this step's death, if reported.
    int killerId = -1; // Object ID that killed the player on this step, if known.
    bool dual = false;
    double x2 = 0, y2 = 0, vx2 = 0, vy2 = 0;
};

class Snapshot {
public:
    virtual ~Snapshot() = default;
    // Estimate the bytes this snapshot keeps alive, including its own storage.
    // Return 0 if unavailable. The snapshot count still limits opaque snapshots.
    virtual std::size_t retainedBytes() const noexcept { return 0; }
};

class Simulator {
public:
    virtual ~Simulator() = default;
    virtual bool ready() const = 0;
    virtual bool reset() = 0; // Fresh start, including held inputs and RNG.
    virtual Observation observe() const = 0;
    // A snapshot must remain immutable and restorable across all subsequent
    // steps/restores in this search. Return null on failure.
    virtual std::shared_ptr<Snapshot> capture() = 0;
    virtual bool restore(std::shared_ptr<Snapshot> const&) = 0;
    // Optional: clear a recoverable adapter error after a rejected snapshot,
    // so the caller can fall back to full-prefix replay instead of aborting.
    virtual void clearError() {}
    // Apply the full hold mask for exactly one deterministic engine tick.
    // Bits 0..5: jump1, left1, right1, jump2, left2, right2.
    virtual Observation step(std::uint8_t mask) = 0;
};

struct Action {
    std::uint8_t mask = 0;
    std::uint32_t ticks = 0;
    bool operator==(Action const&) const = default;
};

using Route = std::vector<Action>;

// Diagnostics only: one record per finished repair candidate. editTick is the
// first tick where the candidate differs from the best history, editRun the
// length of that differing run and editMask the mask written there.
struct RepairProbe {
    std::uint64_t hash = 0;
    std::uint32_t attempt = 0;
    std::uint32_t survivedTick = 0;
    std::uint32_t editTick = 0;
    std::uint32_t editRun = 0;
    std::uint8_t editMask = 0;
    std::uint32_t bestTick = 0;
    float bestProgress = 0;
    double x = 0, y = 0;
    int killerId = -1;
    double killerX = 0, killerY = 0;
    std::uint8_t mode = 0;
    bool upsideDown = false;
    bool alive = true;
    bool complete = false;
};

enum class SearchStatus {
    Running,
    Validating,
    Solved,
    Exhausted,
    BudgetExceeded,
    Cancelled,
    SimulatorError,
    ValidationFailed,
};

struct SearchSettings {
    bool platformer = false;
    bool twoPlayer = false; // Independent P2 controls. Shared dual uses false.
    bool prefixReplay = false; // Reconstruct branches from reset; no snapshots.
    bool deathGuidance = true; // Prioritize surviving siblings near a failed branch.
    bool repairWarmStart = false; // Try local press/release repairs around each new death first.
    Route seedRoute = {}; // Desync recovery: validate and locally repair this route first.
    bool hillClimb = true; // Snapshot-assisted stochastic fallback for long routes.
    bool hillFromRepair = false; // Seed hill from the best repair prefix instead of tick zero.
    std::size_t maxRepairAttempts = 4096; // Total attempts; queued candidates are capped separately.
    std::uint32_t maxRepairPrefixTicks = 8192; // Long-route solvers can raise this to 32768.
    std::uint32_t repairWindowTicks = 512; // How far before a death a repair may edit inputs.
    std::size_t maxRepairBacktracks = 4; // Checkpoint restores before the local repair gives up.
    std::vector<std::uint32_t> actionTicks = {1, 2, 4, 8, 16, 32};
    std::size_t beamWidth = 12; // Retained states per progress bucket.
    std::size_t progressBuckets = 16; // Equal bands across [0, 100].
    std::chrono::milliseconds maxWallTime{30'000}; // Cumulative time inside pump().
    std::uint64_t maxSimTicks = 250'000; // Search, reconstruction, and validation combined.
    std::size_t maxSnapshots = 256; // Retained state cap in prefix mode.
    std::size_t maxMemoryBytes = 128 * 1024 * 1024; // Core storage plus reported snapshot bytes.
    std::uint32_t maxRunTicks = 120'000; // Per route, measured from reset.
    std::size_t maxValidationFailures = 16; // Candidate and prefix failures combined.
    std::size_t maxRejectedRoutes = 256; // Exact canonical routes; never evicted.
    // Optional diagnostics sink, called on the search thread for every finished
    // repair candidate. It must not touch the simulator and never affects search.
    std::function<void(RepairProbe const&)> onRepairProbe;
};

struct SearchStats {
    float bestProgress = 0;
    double bestX = 0;
    double bestY = 0;
    std::uint64_t explored = 0; // Action trajectories tried, including failed ones.
    std::uint64_t rejectedCandidates = 0; // Candidates that failed fresh validation.
    std::uint64_t dedupSkipped = 0; // Exact rejected routes not validated again.
    std::uint64_t prefixFailures = 0; // Prefix died or completed before its branch point.
    std::uint64_t simulatedTicks = 0; // Search, reconstruction, and validation steps.
    std::size_t liveSnapshots = 0;
    std::size_t peakSnapshots = 0;
    std::size_t memoryBytes = 0;
    std::size_t peakMemoryBytes = 0;
    std::uint32_t repairBestTick = 0;
    std::size_t repairAttempts = 0;
    std::size_t repairQueueSize = 0;
    std::size_t repairBacktracks = 0; // Checkpoints restored after a local dead end.
    bool repairActive = false;
    // Deepest death seen in this search, for diagnostics only. It is updated
    // when a death is at least as deep as the recorded one.
    int lastKillerId = -1;
    std::uint32_t lastDeathTick = 0;
    double lastDeathX = 0, lastDeathY = 0;
    double lastKillerX = 0, lastKillerY = 0;
    std::uint8_t lastDeathMode = 0;
    bool lastDeathUpsideDown = false;
};

// Drive on the simulator's owning thread. It must outlive Search and must not
// be used externally during a search. Each adapter call is indivisible, so a
// slow call can overrun a time slice. Neither zero-sized slice does any work.
class Search {
public:
    explicit Search(Simulator&, SearchSettings = {});
    ~Search();
    Search(Search const&) = delete;
    Search& operator=(Search const&) = delete;

    SearchStatus pump(std::chrono::milliseconds maxSlice);
    SearchStatus pump(std::size_t tickBudget);
    void cancel();

    [[nodiscard]] SearchStatus status() const noexcept;
    [[nodiscard]] SearchStats const& stats() const noexcept;
    // Published only in Solved, after a fresh reset and a full replay.
    // An empty route is valid if both resets report completion at tick zero.
    [[nodiscard]] Route const& solution() const noexcept;
    // Best surviving prefix found so far (may be empty). Lets the caller
    // continue in chunks instead of restarting from scratch after a budget stop.
    [[nodiscard]] Route bestRoute() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pilot
