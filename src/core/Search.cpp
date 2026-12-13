#include "Search.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <list>
#include <memory_resource>
#include <new>
#include <optional>
#include <random>
#include <stdexcept>
#include <utility>
#include <unordered_map>
#include <unordered_set>

namespace pilot {
namespace {

using Clock = std::chrono::steady_clock;
using Milliseconds = std::chrono::duration<double, std::milli>;

float percent(float progress) {
    return std::isfinite(progress) ? std::clamp(progress, 0.0f, 100.0f) : 0.0f;
}

// Accounts for actual allocator requests and the adapter's snapshot estimates.
class MemoryBudget final : public std::pmr::memory_resource {
public:
    MemoryBudget(SearchStats& stats, std::size_t limit) : stats_(stats), limit_(limit) {}

    bool fits(std::size_t bytes) const {
        return stats_.memoryBytes <= limit_ && bytes <= limit_ - stats_.memoryBytes;
    }
    void add(std::size_t bytes) {
        stats_.memoryBytes += bytes;
        stats_.peakMemoryBytes = std::max(stats_.peakMemoryBytes, stats_.memoryBytes);
    }
    void remove(std::size_t bytes) {
        stats_.memoryBytes = bytes <= stats_.memoryBytes ? stats_.memoryBytes - bytes : 0;
    }

private:
    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        if (!fits(bytes)) {
            throw std::bad_alloc{};
        }
        auto* result = std::pmr::new_delete_resource()->allocate(bytes, alignment);
        add(bytes);
        return result;
    }
    void do_deallocate(void* address, std::size_t bytes, std::size_t alignment) override {
        std::pmr::new_delete_resource()->deallocate(address, bytes, alignment);
        remove(bytes);
    }
    bool do_is_equal(memory_resource const& other) const noexcept override {
        return this == &other;
    }

    SearchStats& stats_;
    std::size_t limit_;
};

// Only the frontier and the parent being expanded hold engine snapshots.
struct Trace {
    Trace(std::shared_ptr<Trace> prev, Action input) : parent(std::move(prev)), action(input) {}
    ~Trace() {
        // Free an unshared suffix iteratively, even for long runs of single ticks.
        while (parent && parent.use_count() == 1) {
            auto next = std::move(parent->parent);
            parent = std::move(next);
        }
    }

    std::shared_ptr<Trace> parent;
    Action action;
};

struct Node {
    std::uint32_t ticks = 0;
    float progress = 0;
    std::uint64_t key = 0;
    std::size_t bucket = 0;
    std::uint8_t phase = 0; // Grounded / held / mode signature, for diversity.
    std::shared_ptr<Trace> trace;
    std::shared_ptr<Snapshot> snapshot;
    std::size_t snapshotBytes = 0;
    std::uint64_t rescueGeneration = 0;
    std::uint32_t rescueDistance = 0;
    float hazardDist = 1000.f;
    std::uint8_t mode = 0;
};

bool flying(std::uint8_t mode) {
    // Ship, UFO, wave, swing: clearance separates safe lines from wall grazing.
    return mode == 1 || mode == 3 || mode == 4 || mode == 7;
}

bool better(Node const& first, Node const& second) {
    if (first.progress != second.progress) {
        return first.progress > second.progress;
    }
    // Symmetric condition: only compare clearance inside one flying-mode class,
    // so the ordering stays a strict weak ordering across portal transitions.
    if (flying(first.mode) && flying(second.mode) && first.hazardDist != second.hazardDist) {
        return first.hazardDist > second.hazardDist;
    }
    if (first.ticks != second.ticks) {
        return first.ticks < second.ticks;
    }
    return first.key < second.key;
}

bool active(SearchStatus status) {
    return status == SearchStatus::Running || status == SearchStatus::Validating;
}

} // namespace

class Search::Impl {
public:
    Impl(Simulator& simulator, SearchSettings settings)
        : sim_(simulator), settings_(std::move(settings)),
          memory_(stats_, settings_.maxMemoryBytes) {
        auto requested = std::move(settings_.actionTicks);
        try {
            // An empty PMR container can allocate on some standard libraries.
            auto& working = working_.emplace(&memory_);
            auto& durations = working.durations;
            durations.push_back(1);
            for (auto ticks : requested) {
                if (ticks > 1 && ticks <= settings_.maxRunTicks) {
                    durations.push_back(ticks);
                }
            }
            std::sort(durations.begin(), durations.end());
            durations.erase(std::unique(durations.begin(), durations.end()), durations.end());
            working.bucketSizes.resize(std::max<std::size_t>(1, settings_.progressBuckets));
        } catch (std::bad_alloc const&) {
            finish(SearchStatus::BudgetExceeded);
        } catch (std::length_error const&) {
            finish(SearchStatus::BudgetExceeded);
        }

        constexpr std::array<std::uint8_t, 6> platformerMasks{0, 1, 2, 3, 4, 5};
        const std::size_t p1Count = settings_.platformer ? platformerMasks.size() : 2;
        const std::size_t p2Count = settings_.twoPlayer ? p1Count : 1;
        for (std::size_t p2 = 0; p2 < p2Count; ++p2) {
            for (std::size_t p1 = 0; p1 < p1Count; ++p1) {
                masks_[maskCount_++] = static_cast<std::uint8_t>(
                    platformerMasks[p1] | (platformerMasks[p2] << 3));
            }
        }
        if (settings_.repairWarmStart && status_ == SearchStatus::Running) {
            // Reserve a conservative upper bound for queue, attempted routes,
            // tails and temporary frames. The queue itself is capped as well.
            if (settings_.maxRepairAttempts > 4096) {
                finish(SearchStatus::BudgetExceeded);
            } else {
                const std::size_t maxPrefix = settings_.maxRepairPrefixTicks;
                const std::size_t routeActionBudget = maxPrefix == 8192
                    ? maxPrefix : MaxRepairRouteActions;
                const auto queued = std::min<std::size_t>(settings_.maxRepairAttempts, 192);
                const auto reserve = 3 * queued *
                    (sizeof(Route) + routeActionBudget * sizeof(Action)) + 10 * maxPrefix;
                if (!memory_.fits(reserve)) {
                    finish(SearchStatus::BudgetExceeded);
                } else {
                    repairReservedBytes_ = reserve;
                    memory_.add(repairReservedBytes_);
                    // A desynced route enters the same repair pipeline as an
                    // internal candidate: its first death seeds local edits.
                    repairCandidate_ = settings_.seedRoute;
                    stats_.repairActive = true;
                    phase_ = Phase::RepairReset;
                }
            }
        }
    }

    SearchStatus pump(Milliseconds slice, std::uint64_t tickBudget) {
        if (!active(status_) || slice <= Milliseconds::zero() || tickBudget == 0) {
            return status_;
        }
        const auto start = Clock::now();
        const auto startTicks = stats_.simulatedTicks;
        try {
            while (active(status_)) {
                // A verified route is a solution even when the wall clock ran
                // out during the same slice; never discard it as over-budget.
                if (verified_) {
                    finish(SearchStatus::Solved);
                    break;
                }
                const Milliseconds elapsed = Clock::now() - start;
                if (spent_ + elapsed >= settings_.maxWallTime) {
                    finish(SearchStatus::BudgetExceeded);
                    break;
                }
                if (elapsed >= slice || stats_.simulatedTicks - startTicks >= tickBudget) {
                    break;
                }
                if (!work()) {
                    break;
                }
            }
        } catch (std::bad_alloc const&) {
            finish(SearchStatus::BudgetExceeded);
        } catch (...) {
            finish(SearchStatus::SimulatorError);
        }
        spent_ += Clock::now() - start;
        return status_;
    }

    void cancel() {
        if (active(status_)) {
            finish(SearchStatus::Cancelled);
        }
    }

    SearchStatus status() const noexcept { return status_; }
    SearchStats const& stats() const noexcept { return stats_; }
    Route const& solution() const noexcept {
        static const Route empty;
        return status_ == SearchStatus::Solved ? route_ : empty;
    }
    Route bestRoute() const {
        const auto ticks = [](Route const& route) {
            std::uint64_t total = 0;
            for (auto const& action : route) total += action.ticks;
            return total;
        };
        Route best = bestBeamRoute_;
        auto bestTicks = ticks(best);
        auto const* repairBest = repairDeepestFrames_.size() > repairFrames_.size()
            ? &repairDeepestFrames_ : &repairFrames_;
        if (repairBest->size() > bestTicks) {
            best = compress(*repairBest);
            bestTicks = repairBest->size();
        }
        if (ticks(hillBest_) > bestTicks) return hillBest_;
        return best;
    }

private:
    using Frontier = std::pmr::list<Node>;

    struct Working {
        explicit Working(std::pmr::memory_resource* memory)
            : durations(memory), bucketSizes(memory), frontier(memory),
              prefix(memory), rejected(memory) {}

        std::pmr::vector<std::uint32_t> durations;
        std::pmr::vector<std::size_t> bucketSizes;
        Frontier frontier;
        std::pmr::vector<Trace const*> prefix;
        std::pmr::list<std::pmr::vector<Action>> rejected;
    };

    struct RepairCheckpoint {
        std::vector<std::uint8_t> frames;
        std::vector<bool> grounded;
        float progress = -1.f;
        std::uint64_t outcome = 0;
        std::uint32_t contactTick = 0;
        std::uint32_t touchTick = 0;
    };

    enum class Phase { RepairReset, RepairObserve, RepairStep,
                       HillReset, HillRestore, HillStep, HillRebuildReset, HillRebuildStep,
                       Ready, Reset, Observe, Root, Select, Restore, PrefixBuild,
                       PrefixReset, PrefixObserve, PrefixStep, Step, Retain,
                       ReplayReset, ReplayObserve, ReplayStep };

    bool work() {
        switch (phase_) {
        case Phase::RepairReset: {
            // Fast path: evaluate this candidate from a snapshot near the death
            // instead of replaying thousands of ticks from the start. Every
            // fast-path improvement is confirmed by a full replay afterwards.
            const bool canFast = !repairConfirmFullReplay_ && !repairSnapshotsDisabled_ &&
                repairBaseSnapshot_ && repairBaseHistory_ == repairHash(compress(repairFrames_)) &&
                repairBaseTick_ > 0 && repairBaseTick_ < repairBestTick_ &&
                repairBestTick_ - repairBaseTick_ <= 512 && candidateSharesPrefix(repairBaseTick_);
            if (canFast) {
                if (sim_.restore(repairBaseSnapshot_)) {
                    repairUsedSnapshot_ = true;
                    repairTick_ = repairBaseTick_;
                    repairContactTick_ = repairBestContactTick_;
                    repairTouchTick_ = repairBestTouchTick_;
                    const auto groundedPrefix = std::min<std::size_t>(
                        repairBaseTick_, repairBestGroundedFrames_.size());
                    repairGroundedFrames_.assign(repairBestGroundedFrames_.begin(),
                        repairBestGroundedFrames_.begin() + groundedPrefix);
                    repairIndex_ = 0;
                    repairOffset_ = 0;
                    while (repairIndex_ < repairCandidate_.size() &&
                           repairOffset_ + repairCandidate_[repairIndex_].ticks <= repairBaseTick_) {
                        repairOffset_ += repairCandidate_[repairIndex_].ticks;
                        ++repairIndex_;
                    }
                    if (repairIndex_ < repairCandidate_.size()) {
                        repairOffset_ = repairBaseTick_ - repairOffset_;
                    }
                    phase_ = Phase::RepairObserve;
                    break;
                }
                // A failed native restore is not a candidate failure: stop
                // trusting snapshots on this level and use full replays.
                sim_.clearError();
                repairSnapshotsDisabled_ = true;
            }
            repairUsedSnapshot_ = false;
            // A fast-path improvement/completion is replayed from zero for
            // confirmation. Reset every per-attempt cursor, not only the
            // simulator; otherwise the old death tick and tail are counted a
            // second time and an early death can look like a deeper prefix.
            repairIndex_ = 0;
            repairOffset_ = 0;
            repairTick_ = 0;
            repairTail_.clear();
            repairContactTick_ = 0;
            repairTouchTick_ = 0;
            repairGroundedFrames_.clear();
            if (!sim_.reset()) {
                finish(SearchStatus::SimulatorError);
            } else {
                phase_ = Phase::RepairObserve;
            }
            break;
        }
        case Phase::RepairObserve:
            last_ = sim_.observe();
            updateProgress();
            repairFlightAnchorY_ = static_cast<float>(last_.y);
            repairLastMode_ = last_.mode;
            // Speed sampling starts from the real spawn position of this attempt.
            repairPrevTick_ = 0;
            repairPrevX_ = last_.x;
            repairSpeedX_ = DefaultSpeedX;
            repairAttemptBestProgress_ = percent(last_.progress);
            repairAttemptBestX_ = last_.x;
            repairStagnationTicks_ = 0;
            if (last_.complete) {
                solveRepair({});
            } else if (!last_.alive) {
                beginNextRepair();
            } else {
                phase_ = Phase::RepairStep;
            }
            break;
        case Phase::RepairStep:
            repairStep();
            break;
        case Phase::HillReset:
            hillReset();
            break;
        case Phase::HillRestore:
            hillRestore();
            break;
        case Phase::HillStep:
            hillStep();
            break;
        case Phase::HillRebuildReset:
            if (!sim_.reset()) {
                disableHill();
            } else {
                hillReplayIndex_ = 0;
                hillReplayOffset_ = 0;
                hillReplayTick_ = 0;
                phase_ = Phase::HillRebuildStep;
            }
            break;
        case Phase::HillRebuildStep:
            hillRebuildStep();
            break;
        case Phase::Ready:
            if (!sim_.ready()) {
                return false;
            }
            phase_ = Phase::Reset;
            break;
        case Phase::Reset:
            phase_ = Phase::Observe;
            if (!sim_.reset()) {
                finish(SearchStatus::SimulatorError);
            }
            break;
        case Phase::Observe:
            last_ = sim_.observe();
            updateProgress();
            if (last_.complete) {
                beginReplay({}, 0, 0);
            } else if (!last_.alive) {
                finish(SearchStatus::Exhausted);
            } else if (!settings_.maxRunTicks || !settings_.maxSnapshots ||
                       !settings_.beamWidth || !settings_.maxSimTicks) {
                finish(SearchStatus::BudgetExceeded);
            } else {
                phase_ = Phase::Root;
            }
            break;
        case Phase::Root:
            retain(makeNode(0));
            phase_ = Phase::Select;
            break;
        case Phase::Select:
            selectParent();
            break;
        case Phase::Restore:
            if (settings_.prefixReplay) {
                working_->prefix.clear();
                prefixLink_ = parent_.trace.get();
                phase_ = Phase::PrefixBuild;
                break;
            }
            if (!sim_.restore(parent_.snapshot)) {
                finish(SearchStatus::SimulatorError);
                break;
            }
            beginAction();
            break;
        case Phase::PrefixBuild:
            if (prefixLink_) {
                working_->prefix.push_back(prefixLink_);
                prefixLink_ = prefixLink_->parent.get();
            } else {
                prefixIndex_ = working_->prefix.size();
                prefixTicks_ = 0;
                phase_ = Phase::PrefixReset;
            }
            break;
        case Phase::PrefixReset:
            if (!sim_.reset()) {
                finish(SearchStatus::SimulatorError);
            } else {
                phase_ = Phase::PrefixObserve;
            }
            break;
        case Phase::PrefixObserve:
            last_ = sim_.observe();
            if (!last_.alive || last_.complete) {
                discardPrefix();
            } else if (prefixIndex_ == 0) {
                beginAction();
            } else {
                phase_ = Phase::PrefixStep;
            }
            break;
        case Phase::PrefixStep:
            prefixStep();
            break;
        case Phase::Step:
            searchStep();
            break;
        case Phase::Retain:
            retain(makeNode(parent_.ticks + actionTicks_));
            if (!active(status_)) {
                break;
            }
            // Keep stepping the same hold to sample its next duration. If that
            // duration crosses the run limit, searchStep checks the final prefix.
            if (++durationIndex_ == working_->durations.size()) {
                nextMask();
            } else {
                phase_ = Phase::Step;
            }
            break;
        case Phase::ReplayReset:
            if (!sim_.reset()) {
                finish(SearchStatus::SimulatorError);
            } else {
                phase_ = Phase::ReplayObserve;
            }
            break;
        case Phase::ReplayObserve:
            last_ = sim_.observe();
            if (route_.empty()) {
                if (last_.complete) {
                    verified_ = true;
                } else {
                    discardCandidate();
                }
            } else if (!last_.alive || last_.complete) {
                discardCandidate();
            } else {
                phase_ = Phase::ReplayStep;
            }
            break;
        case Phase::ReplayStep:
            replayStep();
            break;
        }
        return true;
    }

    static void appendAction(Route& route, std::uint8_t mask, std::uint32_t ticks) {
        if (!ticks) return;
        if (!route.empty() && route.back().mask == mask) {
            route.back().ticks += ticks;
        } else {
            route.push_back({mask, ticks});
        }
    }

    static std::uint64_t repairHash(Route const& route) {
        std::uint64_t hash = 14695981039346656037ull;
        for (auto const& action : route) {
            hash ^= action.mask;
            hash *= 1099511628211ull;
            hash ^= action.ticks;
            hash *= 1099511628211ull;
        }
        return hash;
    }

    static std::uint64_t repairOutcome(std::uint32_t tick, Observation const& observation) {
        std::uint64_t hash = 14695981039346656037ull;
        const auto add = [&hash](std::uint64_t value) {
            hash ^= value;
            hash *= 1099511628211ull;
        };
        add(tick);
        add(static_cast<std::uint32_t>(observation.killerId + 1));
        add(observation.mode);
        add(observation.upsideDown);
        add(static_cast<std::int64_t>(std::llround(observation.x * 100.0)));
        add(static_cast<std::int64_t>(std::llround(observation.y * 100.0)));
        return hash;
    }

    Route repairHistory(std::uint32_t ticks) const {
        Route history;
        auto remaining = ticks;
        for (auto const& action : repairCandidate_) {
            if (!remaining) break;
            const auto count = std::min(action.ticks, remaining);
            appendAction(history, action.mask, count);
            remaining -= count;
            if (count < action.ticks) break;
        }
        for (auto const& action : repairTail_) {
            if (!remaining) break;
            const auto count = std::min(action.ticks, remaining);
            appendAction(history, action.mask, count);
            remaining -= count;
        }
        // The tail normally covers this exactly; keep a defensive fallback for
        // a simulator that terminates before an expected tail can be recorded.
        if (remaining) appendAction(history, 0, remaining);
        return history;
    }

    static std::vector<std::uint8_t> flatten(Route const& route) {
        std::vector<std::uint8_t> frames;
        for (auto const& action : route) {
            frames.insert(frames.end(), action.ticks, action.mask);
        }
        return frames;
    }

    static Route compress(std::vector<std::uint8_t> const& frames) {
        Route route;
        for (auto mask : frames) appendAction(route, mask, 1);
        return route;
    }

    void solveRepair(Route route) {
        route_ = std::move(route);
        routeBytes_ = route_.capacity() * sizeof(Action);
        if (!memory_.fits(routeBytes_)) {
            finish(SearchStatus::BudgetExceeded);
            return;
        }
        memory_.add(routeBytes_);
        verified_ = true;
    }

    void generateMultiRepairs() {
        // Single-window repairs cannot always establish the right state for a
        // later obstacle. Try a bounded deterministic set of 2-4 span changes.
        std::mt19937 rng(static_cast<std::uint32_t>(repairBestTick_ * 0x9e3779b9u +
            repairMultiRound_ * 0x85ebca6bu));
        const std::array<std::uint32_t, 8> durations{1, 2, 4, 8, 16, 32, 64, 128};
        for (std::size_t candidate = 0; candidate < 256 &&
             repairQueue_.size() < std::min<std::size_t>(settings_.maxRepairAttempts, 192); ++candidate) {
            if (repairQueueFull()) return;
            auto frames = repairFrames_;
            const auto changes = 2 + candidate % 3;
            for (std::size_t change = 0; change < changes; ++change) {
                const bool nearDeath = (rng() % 100) < 70;
                const auto window = std::min<std::uint32_t>(repairBestTick_, settings_.repairWindowTicks);
                const auto start = nearDeath && repairBestTick_ > window
                    ? repairBestTick_ - window + (rng() % window)
                    : rng() % repairBestTick_;
                const auto duration = durations[rng() % durations.size()];
                const auto end = std::min<std::uint32_t>(repairBestTick_, start + duration);
                const auto mask = masks_[rng() % maskCount_];
                std::fill(frames.begin() + start, frames.begin() + end, mask);
            }
            enqueueRepair(compress(frames));
        }
    }

    bool restoreRepairCheckpoint() {
        const auto skip = repairRollbackSkips_[repairBestOutcomeKey_];
        if (repairCheckpoints_.size() <= skip || repairBacktracks_ >= settings_.maxRepairBacktracks) return false;
        ++repairRollbackSkips_[repairBestOutcomeKey_];
        const auto checkpointIndex = repairCheckpoints_.size() - 1 - skip;
        auto checkpoint = std::move(repairCheckpoints_[checkpointIndex]);
        repairCheckpoints_.erase(repairCheckpoints_.begin() + checkpointIndex, repairCheckpoints_.end());
        repairFrames_ = std::move(checkpoint.frames);
        repairBestGroundedFrames_ = std::move(checkpoint.grounded);
        repairBestProgress_ = checkpoint.progress;
        repairBestOutcomeKey_ = checkpoint.outcome;
        repairBestContactTick_ = checkpoint.contactTick;
        repairBestTouchTick_ = checkpoint.touchTick;
        repairContactTick_ = repairBestContactTick_;
        repairTouchTick_ = repairBestTouchTick_;
        repairBestTick_ = static_cast<std::uint32_t>(repairFrames_.size());
        repairBaseHash_ = repairHash(compress(repairFrames_));
        repairMultiRound_ = 0;
        repairSinceImprove_ = 0;
        repairCandidate_.clear();
        repairTail_.clear();
        repairQueue_.clear();
        repairQueueIndex_ = 0;
        releaseRepairBaseSnapshot();
        ++repairBacktracks_;
        stats_.repairBacktracks = repairBacktracks_;
        stats_.repairBestTick = repairBestTick_;
        generateRepairs(false);
        if (repairQueue_.empty() && repairAttempts_ < settings_.maxRepairAttempts) {
            ++repairMultiRound_;
            generateMultiRepairs();
        }
        return true;
    }

    void beginNextRepair() {
        if (repairQueueIndex_ == repairQueue_.size() && repairBestTick_ &&
            repairBestTick_ <= settings_.maxRepairPrefixTicks && repairMultiRound_ < 2 &&
            repairAttempts_ < settings_.maxRepairAttempts) {
            ++repairMultiRound_;
            generateMultiRepairs();
        }
        if (repairQueueIndex_ == repairQueue_.size() && repairBestTick_ &&
            repairBestTick_ <= settings_.maxRepairPrefixTicks && repairAttempts_ < settings_.maxRepairAttempts) {
            restoreRepairCheckpoint();
        }
        if (repairQueueIndex_ == repairQueue_.size() ||
            repairAttempts_ >= settings_.maxRepairAttempts || repairBestTick_ > settings_.maxRepairPrefixTicks) {
            // The bounded local strategy did not solve this level. Leave its
            // temporary routes behind and continue with the ordinary beam.
            releaseRepairBaseSnapshot();
            repairQueue_.clear();
            repairAttempted_.clear();
            repairCandidate_.clear();
            repairTail_.clear();
            // Keep repairFrames_: it is the deepest verified prefix and the
            // caller may need it as a chunk seed after the local search exits.
            releaseRepairReservation();
            stats_.repairActive = false;
            stats_.repairQueueSize = 0;
            phase_ = settings_.hillClimb && !hillDisabled_ ? Phase::HillReset : Phase::Ready;
            return;
        }
        repairCandidate_ = std::move(repairQueue_[repairQueueIndex_++]);
        // Describe the candidate's edit relative to the best history, so a
        // diagnostic log can tell which timing was tried.
        repairEditTick_ = 0;
        repairEditRun_ = 0;
        repairEditMask_ = 0;
        {
            std::uint32_t tick = 0;
            bool started = false;
            bool done = false;
            for (auto const& action : repairCandidate_) {
                if (done) break;
                for (std::uint32_t i = 0; i < action.ticks; ++i, ++tick) {
                    const bool differs = tick >= repairFrames_.size() ||
                        repairFrames_[tick] != action.mask;
                    if (!started) {
                        if (differs) {
                            started = true;
                            repairEditTick_ = tick;
                            repairEditMask_ = action.mask;
                            repairEditRun_ = 1;
                        }
                    } else if (differs && action.mask == repairEditMask_) {
                        ++repairEditRun_;
                    } else {
                        done = true;
                        break;
                    }
                }
            }
        }
        repairTail_.clear();
        repairAttempted_.insert(repairHash(repairCandidate_));
        ++repairAttempts_;
        ++stats_.explored;
        stats_.repairAttempts = repairAttempts_;
        stats_.repairQueueSize = repairQueue_.size() - repairQueueIndex_;
        repairIndex_ = 0;
        repairOffset_ = 0;
        repairTick_ = 0;
        repairGroundedFrames_.clear();
        repairContactTick_ = 0;
        repairTouchTick_ = 0;
        repairPrevTick_ = 0;
        repairPrevX_ = last_.x;
        repairSpeedX_ = DefaultSpeedX;
        repairStagnationTicks_ = 0;
        repairAttemptBestProgress_ = -1.f;
        repairAttemptBestX_ = -std::numeric_limits<double>::infinity();
        phase_ = Phase::RepairReset;
    }

    void enqueueRepair(Route candidate) {
        if (candidate.size() > MaxRepairRouteActions) return;
        if (repairQueue_.size() >= std::min<std::size_t>(settings_.maxRepairAttempts, 192)) return;
        // Half of the general family is a no-op when the base frames already
        // hold that mask: never pay a full replay for the unchanged baseline.
        if (!repairFrames_.empty() && repairHash(candidate) == repairBaseHash_) return;
        if (candidate.empty() || candidate == repairCandidate_ ||
            repairAttempted_.contains(repairHash(candidate)) ||
            std::find(repairQueue_.begin() + repairQueueIndex_, repairQueue_.end(), candidate) != repairQueue_.end()) {
            return;
        }
        repairQueue_.push_back(std::move(candidate));
        stats_.repairQueueSize = repairQueue_.size() - repairQueueIndex_;
    }

    bool repairQueueFull() const {
        return repairQueue_.size() >= std::min<std::size_t>(settings_.maxRepairAttempts, 192);
    }

    // Taps are the natural input of these modes, so a fine edge sweep comes
    // first for them. The cube, ship and robot answer to held presses: they
    // keep the classic order, which solves ordinary obstacles in a dozen
    // candidates instead of paying a full replay for every swept tick.
    static bool tapDriven(std::uint8_t mode) {
        return mode == 2 || mode == 3 || mode == 4 || mode == 6 || mode == 7;
    }

    void generateRepairs(bool includeBallContacts) {
        // A rollback can restore a shorter prefix than the failed attempt that
        // supplied the contact. Never let that stale anchor index past frames.
        const auto anchor = std::min<std::uint32_t>(
            repairTouchTick_ ? repairTouchTick_ : repairContactTick_, repairBestTick_);
        if (includeBallContacts && last_.mode == 2) {
            generateBallContactRepairs();
            generateOrbEarlyHold(anchor);
            generateOrbAvoidance(anchor);
            // Keep solid-wall repairs ahead of the much larger orb-pair
            // family, which can otherwise consume all 192 queue slots.
            generateBallLongFlipRepairs();
            generateOrbPairRepairs(anchor);
        }
        if (tapDriven(last_.mode)) {
            generateEdgeSweep();
            generateContactAndPulses(anchor);
            generateGeneralRepairs();
            return;
        }
        if (anchor > 1 && repairBestTick_ > 1) generateContactAndPulses(anchor);
        generateGeneralRepairs();
        generateEdgeSweep();
    }

    void noteRepairNonImprovement() {
        if (repairSinceImprove_ != std::numeric_limits<std::size_t>::max()) {
            ++repairSinceImprove_;
        }
        // Keep the original repair order while it is making progress. Escalate
        // only after a proven local stall, not on every early improvement.
        if (repairSinceImprove_ != 48 || repairBestTick_ > settings_.maxRepairPrefixTicks) return;
        if (last_.mode == 2) {
            repairQueue_.erase(repairQueue_.begin() + repairQueueIndex_, repairQueue_.end());
            stats_.repairQueueSize = repairQueue_.size() - repairQueueIndex_;
            generateRepairs(true);
            return;
        }
        if ((last_.mode == 0 || last_.mode == 1 || last_.mode == 5) && repairBestTick_ >= 1024) {
            repairQueue_.erase(repairQueue_.begin() + repairQueueIndex_, repairQueue_.end());
            stats_.repairQueueSize = repairQueue_.size() - repairQueueIndex_;
            generateLongJumpRepairs();
            generateRepairs(false);
        }
    }

    void generateLongJumpRepairs() {
        const auto death = repairBestTick_;
        // The classic queue fills with short offsets and never reaches a jump
        // whose approach started several hundred ticks before the killer.
        for (std::uint32_t offset : {160u, 128u, 192u, 96u, 224u, 256u, 64u, 320u}) {
            if (offset >= death) continue;
            for (std::uint32_t duration : {32u, 8u, 1u, 16u, 4u, 64u, 128u, 256u, 2u}) {
                if (repairQueueFull()) return;
                enqueueEdge(death - offset - 1, duration);
            }
        }
    }

    void generateEdgeSweep() {
        const auto death = repairBestTick_;
        // One real press per tick of the last 96 ticks before the death,
        // nearest first. Timing windows are only a few ticks wide, and at 1x
        // speed one tick is ~1.3 units, so this spans ~125 units.
        const auto reach = std::min<std::uint32_t>(death > 1 ? death - 1 : 0, 96u);
        // A ball flip pressed in mid-air is buffered until landing, so most
        // per-tick variants have the same physical outcome. Sample the window
        // coarsely instead of paying a full replay for every tick.
        if (settings_.seedRoute.empty()) {
            for (std::uint32_t back : {1u, 2u, 3u, 4u, 6u, 8u, 12u, 16u, 24u, 32u, 48u, 64u, 96u}) {
                if (back > reach) break;
                if (repairQueueFull()) return;
                enqueueEdge(death - back - 1, 1);
            }
            return;
        }
        // A seeded search has already replayed the coarse sweep at this death:
        // offer two-tick edges over the same window instead of repeating it.
        for (std::uint32_t back : {1u, 2u, 3u, 4u, 6u, 8u, 12u, 16u, 24u, 32u, 48u, 64u, 96u}) {
            if (back > reach) break;
            if (repairQueueFull()) return;
            enqueueEdge(death - back - 1, 2);
        }
    }

    void generateBallContactRepairs() {
        const auto death = repairBestTick_;
        const auto count = std::min<std::size_t>(death, repairBestGroundedFrames_.size());
        if (count < 2) return;

        // Grounded frames are states after each input tick. A transition at i
        // therefore identifies the zero-based input tick that crossed the edge.
        std::vector<std::uint32_t> landings;
        std::optional<std::uint32_t> takeoff;
        for (std::size_t i = 1; i < count; ++i) {
            const bool before = repairBestGroundedFrames_[i - 1];
            const bool now = repairBestGroundedFrames_[i];
            if (now && !before) landings.push_back(static_cast<std::uint32_t>(i));
            if (!now && before) takeoff = static_cast<std::uint32_t>(i);
        }

        // Mid-air ball presses can be buffered until contact. Try a real edge
        // before and through each recent landing, plus releasing an old held
        // input so it cannot swallow that edge.
        const auto first = landings.size() > 3 ? landings.size() - 3 : 0;
        for (auto index = landings.size(); index-- > first;) {
            const auto contact = landings[index];
            if (contact >= death || death - contact > 512) continue;
            for (std::uint32_t lead : {0u, 1u, 2u, 4u, 8u, 16u, 32u}) {
                if (lead > contact) continue;
                if (repairQueueFull()) return;
                enqueueEdge(contact - lead, lead + 2);
            }
            // Some ceilings need a flip without carrying a held input through
            // the next contact. Offer the same anchors as single-tick taps.
            for (std::uint32_t lead : {0u, 1u, 2u, 4u, 8u, 16u, 32u}) {
                if (lead > contact) continue;
                if (repairQueueFull()) return;
                enqueueEdge(contact - lead, 1);
            }
            for (std::uint32_t span : {2u, 4u, 8u, 16u}) {
                if (repairQueueFull()) return;
                const auto start = contact > span ? contact - span : 0;
                enqueueRelease(start, contact);
            }
        }

        // The ceiling edge is a takeoff, not a landing: the last grounded input
        // is the final opportunity to flip before rising into the next spikes.
        if (takeoff && *takeoff < death && death - *takeoff <= 512) {
            const auto edge = *takeoff;
            for (std::uint32_t lead : {0u, 1u, 2u, 4u, 8u, 16u, 32u}) {
                if (lead > edge) continue;
                if (repairQueueFull()) return;
                enqueueEdge(edge - lead, lead + 1);
            }
            for (std::uint32_t lead : {0u, 1u, 2u, 4u, 8u, 16u, 32u}) {
                if (lead > edge) continue;
                if (repairQueueFull()) return;
                enqueueEdge(edge - lead, 1);
            }
            for (std::uint32_t span : {2u, 4u, 8u, 16u}) {
                if (repairQueueFull()) return;
                const auto start = edge > span ? edge - span : 0;
                enqueueRelease(start, edge);
            }
        }
    }

    void generateOrbEarlyHold(std::uint32_t anchor) {
        if (anchor <= 1 || (!repairTouchTick_ && last_.nextOrbX <= 0.f)) return;
        const auto death = repairBestTick_;
        // Buffered orb activation may require a hold long before the orb is
        // visible. The classic 1-16 tick lead is too short for these contacts.
        for (std::uint32_t lead : {24u, 32u, 48u, 64u, 96u, 128u, 192u}) {
            if (repairQueueFull()) return;
            const auto start = anchor > lead + 1 ? anchor - lead - 1 : 0;
            const auto end = std::min(death, anchor + 1);
            auto frames = repairFrames_;
            for (auto i = start; i < end; ++i) frames[i] = 1;
            if (start > 0) frames[start - 1] = 0;
            if (end < frames.size()) frames[end] = 0;
            enqueueRepair(compress(frames));
        }
    }

    void generateOrbAvoidance(std::uint32_t anchor) {
        if (anchor <= 1 || (!repairTouchTick_ && last_.nextOrbX <= 0.f)) return;
        const auto death = repairBestTick_;
        // Interaction-first is not enough when the orb launches the ball into
        // a wall. Try the same contact with the button explicitly released.
        for (std::uint32_t span : {4u, 8u, 16u, 32u, 64u}) {
            if (repairQueueFull()) return;
            const auto start = anchor > span ? anchor - span : 0;
            enqueueRelease(start, std::min(death, anchor + span));
        }
    }

    void generateOrbPairRepairs(std::uint32_t anchor) {
        if (anchor <= 1 || (!repairTouchTick_ && last_.nextOrbX <= 0.f)) return;
        const auto death = repairBestTick_;
        const auto applyEdge = [&death](std::vector<std::uint8_t>& frames,
                                       std::uint32_t press, std::uint32_t length) {
            if (press >= death) return;
            if (press > 0) frames[press - 1] = 0;
            for (auto i = press; i < press + length && i < frames.size(); ++i) frames[i] = 1;
            if (press + length < frames.size()) frames[press + length] = 0;
        };
        // Avoiding the orb and approaching the wall are two independent edits.
        // Try them together instead of waiting for random multi-span repair.
        for (std::uint32_t span : {4u, 8u, 16u, 32u}) {
            const auto start = anchor > span ? anchor - span : 0;
            const auto end = std::min(death, anchor + span);
            for (std::uint32_t offset : {32u, 64u, 96u, 128u, 192u, 256u}) {
                if (offset >= death) continue;
                for (std::uint32_t duration : {1u, 2u, 4u, 8u, 16u, 32u}) {
                    if (repairQueueFull()) return;
                    auto frames = repairFrames_;
                    std::fill(frames.begin() + start, frames.begin() + end, 0);
                    applyEdge(frames, death - offset - 1, duration);
                    enqueueRepair(compress(frames));
                }
            }
        }
    }

    void generateBallLongFlipRepairs() {
        const auto death = repairBestTick_;
        // Solid-wall approaches can be determined long before the fatal tick.
        // Contact-anchored candidates stay first; these cover the wider window.
        for (std::uint32_t offset : {160u, 128u, 192u, 96u, 224u, 256u, 64u, 320u, 384u, 512u}) {
            if (offset >= death) continue;
            for (std::uint32_t duration : {1u, 2u, 3u, 4u, 8u, 16u, 32u}) {
                if (repairQueueFull()) return;
                enqueueEdge(death - offset - 1, duration);
            }
        }
    }

    void generateContactAndPulses(std::uint32_t anchor) {
        const auto death = repairBestTick_;
        if (death <= 1) return;
        if (anchor > 1) {
            // A failed attempt proved where an orb/pad was touched. Put a real
            // button edge before that contact instead of trying it too late.
            for (std::uint32_t lead : {1u, 2u, 4u, 8u, 16u}) {
                const auto start = anchor > lead + 1 ? anchor - lead - 1 : 0;
                if (repairQueueFull()) return;
                auto frames = repairFrames_;
                const auto end = std::min<std::size_t>({death, anchor + 1, frames.size()});
                if (start >= end) continue;
                for (auto i = start; i < end; ++i) frames[i] = 1;
                if (start > 0 && frames[start - 1] == 1) frames[start - 1] = 0;
                enqueueRepair(compress(frames));
            }
        }
        // Death-anchored pulses answer a pad or a ledge shortly before the
        // fatal spot. "N units before the pad" becomes ticks through the
        // measured horizontal speed of this attempt (about 1.3 at 1x).
        const bool nearPad = last_.nextPadX > 0.f &&
            std::abs(last_.nextPadX - last_.x) < 120.f && repairSpeedX_ > 0.f;
        if (nearPad) {
            for (std::uint32_t units : {10u, 20u, 40u, 60u, 90u, 120u, 160u}) {
                const auto lead = static_cast<std::uint32_t>(
                    std::max<double>(1.0, units / std::max<double>(0.5, repairSpeedX_)));
                if (death <= lead + 1) continue;
                for (std::uint32_t length : {1u, 3u}) {
                    if (repairQueueFull()) return;
                    enqueueEdge(death - lead - 1, length);
                }
            }
        }
        for (std::uint32_t lead : {4u, 8u, 12u, 16u, 24u, 32u, 48u, 64u}) {
            if (death <= lead + 1) continue;
            for (std::uint32_t length : {1u, 3u}) {
                if (repairQueueFull()) return;
                enqueueEdge(death - lead - 1, length);
            }
        }
    }

    void generateGeneralRepairs() {
        const auto death = repairBestTick_;
        // Start with the usual jump lead, then widen the window. Offset zero
        // changes the fatal tick itself; larger offsets act before it.
        std::vector<std::uint32_t> offsets{32, 40, 48, 52, 56, 60, 64, 72, 80, 96, 24, 16, 8, 4, 0};
        for (std::uint32_t offset = 1; offset <= 128; ++offset) {
            if (std::find(offsets.begin(), offsets.end(), offset) == offsets.end()) {
                offsets.push_back(offset);
            }
        }
        const std::array<std::uint32_t, 11> durations{32, 16, 8, 24, 4, 48, 64, 1, 2, 12, death};
        for (auto offset : offsets) {
            if (offset >= death) continue;
            const auto start = death - offset - 1;
            for (std::size_t maskIndex = 0; maskIndex < maskCount_; ++maskIndex) {
                if (repairQueueFull()) return;
                const auto mask = masks_[maskIndex];
                for (auto duration : durations) {
                    auto frames = repairFrames_;
                    const auto end = std::min<std::uint32_t>(death, start + duration);
                    std::fill(frames.begin() + start, frames.begin() + end, mask);
                    enqueueRepair(compress(frames));
                }
            }
        }
    }

    // One real button edge: release, hold for `length` ticks, release again.
    void enqueueEdge(std::uint32_t press, std::uint32_t length) {
        auto frames = repairFrames_;
        if (press > 0) frames[press - 1] = 0;
        for (auto i = press; i < press + length && i < frames.size(); ++i) frames[i] = 1;
        if (press + length < frames.size()) frames[press + length] = 0;
        enqueueRepair(compress(frames));
    }

    // Clear a held span without introducing a new press at the contact.
    void enqueueRelease(std::uint32_t start, std::uint32_t end) {
        auto frames = repairFrames_;
        if (start >= frames.size()) return;
        const auto finish = std::min<std::size_t>(end, frames.size());
        std::fill(frames.begin() + start, frames.begin() + finish, 0);
        enqueueRepair(compress(frames));
    }

    void finishRepairCandidate() {
        auto history = repairHistory(repairTick_);
        if (settings_.onRepairProbe) {
            RepairProbe probe;
            probe.hash = repairHash(history);
            probe.attempt = static_cast<std::uint32_t>(repairAttempts_);
            probe.survivedTick = repairTick_;
            probe.editTick = repairEditTick_;
            probe.editRun = repairEditRun_;
            probe.editMask = repairEditMask_;
            probe.bestTick = repairBestTick_;
            probe.bestProgress = repairBestProgress_;
            probe.x = last_.x;
            probe.y = last_.y;
            probe.killerId = last_.killerId;
            probe.killerX = last_.killerId >= 0 ? last_.killerX : 0.0;
            probe.killerY = last_.killerId >= 0 ? last_.killerY : 0.0;
            probe.mode = last_.mode;
            probe.upsideDown = last_.upsideDown;
            probe.alive = last_.alive;
            probe.complete = last_.complete;
            settings_.onRepairProbe(probe);
        }
        if (last_.complete) {
            if (repairUsedSnapshot_ && !repairConfirmFullReplay_) {
                // A fast-path completion is only accepted after a full replay.
                repairConfirmFullReplay_ = true;
                phase_ = Phase::RepairReset;
                return;
            }
            solveRepair(std::move(history));
            return;
        }
        recordDeath(repairTick_);
        const auto score = percent(last_.progress);
        const auto outcome = repairOutcome(repairTick_, last_);
        const bool improved = score > repairBestProgress_ + .0001f ||
            (score >= repairBestProgress_ - .0001f && repairTick_ > repairBestTick_);
        if (improved && repairUsedSnapshot_ && !repairConfirmFullReplay_) {
            // Same confirmation rule for a fast-path improvement.
            repairConfirmFullReplay_ = true;
            phase_ = Phase::RepairReset;
            return;
        }
        if (repairConfirmFullReplay_ && !improved) {
            // The fast-path improvement did not survive a full replay: stop
            // trusting snapshots on this level and move to the next candidate.
            repairConfirmFullReplay_ = false;
            repairSnapshotsDisabled_ = true;
            noteRepairNonImprovement();
            beginNextRepair();
            return;
        }
        repairConfirmFullReplay_ = false;
        if (improved) {
            if (repairTick_ > repairBestTick_ && !repairFrames_.empty()) {
                if (repairCheckpoints_.size() >= 6) repairCheckpoints_.erase(repairCheckpoints_.begin());
                repairCheckpoints_.push_back({repairFrames_, repairBestGroundedFrames_, repairBestProgress_, repairBestOutcomeKey_,
                    repairBestContactTick_, repairBestTouchTick_});
            }
            repairSinceImprove_ = 0;
            repairBestProgress_ = score;
            repairBestContactTick_ = repairContactTick_;
            repairBestTouchTick_ = repairTouchTick_;
            repairBestOutcomeKey_ = outcome;
            repairBestTick_ = repairTick_;
            repairMultiRound_ = 0;
            stats_.repairBestTick = repairBestTick_;
            repairFrames_ = flatten(history);
            if (repairFrames_.size() > repairDeepestFrames_.size()) {
                repairDeepestFrames_ = repairFrames_;
                repairBacktracks_ = 0;
                stats_.repairBacktracks = 0;
            }
            repairBestGroundedFrames_ = repairGroundedFrames_;
            repairBaseHash_ = repairHash(compress(repairFrames_));
            releaseRepairBaseSnapshot();
            std::vector<Route> alternatives;
            for (auto i = repairQueueIndex_; i < repairQueue_.size(); ++i) {
                alternatives.push_back(std::move(repairQueue_[i]));
            }
            repairQueue_.clear();
            repairQueueIndex_ = 0;
            stats_.repairQueueSize = 0;
            if (repairBestTick_ <= settings_.maxRepairPrefixTicks) {
                generateRepairs(false);
                // Preserve earlier alternatives for backtracking instead of
                // committing to the newest improved prefix unconditionally.
                for (auto& alternative : alternatives) enqueueRepair(std::move(alternative));
            }
        } else {
            noteRepairNonImprovement();
        }
        beginNextRepair();
    }

    std::uint8_t repairContinuationMask() const {
        if (settings_.platformer) {
            // Keep P2's current controls while moving P1 toward the usual goal.
            return static_cast<std::uint8_t>((last_.heldMask & 56) | 4);
        }
        if (last_.mode != 1) return 0;
        // Press and release swap meaning for an upside-down ship.
        const std::uint8_t up = last_.upsideDown ? 0 : 1;
        const std::uint8_t down = last_.upsideDown ? 1 : 0;
        // Corridor safety first: move away from the nearest wall instead of
        // chasing a fixed altitude band (that used to fly into the ceiling).
        if (last_.hazardDist < 70.f) {
            if (last_.hazardY > last_.y + 5.f) return down; // wall above
            if (last_.hazardY < last_.y - 5.f) return up; // wall below
        }
        // Hard offscreen guard, then damp vertical speed inside a broad band.
        if (last_.y > repairFlightAnchorY_ + 220.f) return down;
        if (last_.y < repairFlightAnchorY_ - 60.f) return up;
        const auto velocity = static_cast<float>(last_.vy);
        if (velocity > 30.f) return down;
        if (velocity < -30.f) return up;
        return last_.heldMask & 1;
    }

    void repairStep() {
        if (repairTick_ >= settings_.maxRunTicks) {
            beginNextRepair();
            return;
        }
        if (!canStep()) return;
        if (last_.mode != repairLastMode_) {
            repairFlightAnchorY_ = static_cast<float>(last_.y);
            repairLastMode_ = last_.mode;
        }
        std::uint8_t mask = 0;
        if (repairIndex_ < repairCandidate_.size()) {
            mask = repairCandidate_[repairIndex_].mask;
        } else {
            mask = repairContinuationMask();
            appendAction(repairTail_, mask, 1);
        }
        last_ = sim_.step(mask);
        ++repairTick_;
        repairGroundedFrames_.push_back(last_.grounded);
        // One snapshot per best history, captured on the way through a full
        // replay; later candidates in this round can start from it instead.
        if (!repairUsedSnapshot_ && !repairSnapshotsDisabled_ && !repairBaseSnapshot_ &&
            repairTick_ == repairSnapshotTick() && candidateSharesPrefix(repairSnapshotTick())) {
            captureRepairSnapshot();
        }
        // Measure horizontal speed so effect-anchored repairs can convert
        // "N units before the pad" into exact ticks on any speed portal.
        if ((repairTick_ & 15u) == 0 && repairTick_ > repairPrevTick_) {
            const auto dx = last_.x - repairPrevX_;
            const auto dt = repairTick_ - repairPrevTick_;
            repairSpeedX_ = std::max(0.5f, static_cast<float>(dx / dt));
            repairPrevTick_ = repairTick_;
            repairPrevX_ = last_.x;
        }
        if (!repairContactTick_ && (last_.ringNear || last_.padNear)) {
            repairContactTick_ = repairTick_;
        }
        // Keep the last contact before a death, not the first one of the run:
        // an unrelated earlier orb must not become the repair anchor.
        if (last_.ringTouch || last_.padTouch) {
            repairTouchTick_ = repairTick_;
        }
        if (repairIndex_ < repairCandidate_.size() &&
            ++repairOffset_ == repairCandidate_[repairIndex_].ticks) {
            ++repairIndex_;
            repairOffset_ = 0;
        }
        updateProgress();
        const auto attemptProgress = percent(last_.progress);
        if (attemptProgress > repairAttemptBestProgress_ + .0001f ||
            last_.x > repairAttemptBestX_ + .01) {
            repairAttemptBestProgress_ = std::max(repairAttemptBestProgress_, attemptProgress);
            repairAttemptBestX_ = std::max(repairAttemptBestX_, last_.x);
            repairStagnationTicks_ = 0;
        } else {
            ++repairStagnationTicks_;
        }
        if (last_.complete || !last_.alive || repairTick_ >= settings_.maxRunTicks) {
            finishRepairCandidate();
        } else if (repairStagnationTicks_ >= 240) {
            // A stationary mode must not consume the whole route budget before
            // the ordinary beam gets a chance to reconstruct alternatives.
            beginNextRepair();
        }
    }

    void releaseHillSnapshot() {
        if (!hillSnapshot_) return;
        hillSnapshot_.reset();
        memory_.remove(hillSnapshotBytes_);
        hillSnapshotBytes_ = 0;
        --stats_.liveSnapshots;
    }

    void disableHill() {
        hillDisabled_ = true;
        releaseHillSnapshot();
        phase_ = Phase::Ready;
    }

    std::uint32_t repairSnapshotTick() const {
        return repairBestTick_ > 192 ? repairBestTick_ - 192 : 0;
    }

    bool candidateSharesPrefix(std::uint32_t ticks) const {
        std::uint32_t tick = 0;
        for (auto const& action : repairCandidate_) {
            for (std::uint32_t i = 0; i < action.ticks; ++i, ++tick) {
                if (tick >= ticks) return true;
                if (tick >= repairFrames_.size() || repairFrames_[tick] != action.mask) return false;
            }
        }
        return true;
    }

    void releaseRepairBaseSnapshot() {
        if (!repairBaseSnapshot_) return;
        repairBaseSnapshot_.reset();
        memory_.remove(repairBaseSnapshotBytes_);
        repairBaseSnapshotBytes_ = 0;
        if (stats_.liveSnapshots) --stats_.liveSnapshots;
    }

    void captureRepairSnapshot() {
        auto snapshot = sim_.capture();
        if (!snapshot) { repairSnapshotsDisabled_ = true; return; }
        const auto bytes = snapshot->retainedBytes();
        // A snapshot that does not fit the budget only disables the fast path;
        // it is not a reason to abandon the whole search.
        if (!memory_.fits(bytes)) { repairSnapshotsDisabled_ = true; return; }
        repairBaseSnapshot_ = std::move(snapshot);
        repairBaseSnapshotBytes_ = bytes;
        memory_.add(bytes);
        ++stats_.liveSnapshots;
        stats_.peakSnapshots = std::max(stats_.peakSnapshots, stats_.liveSnapshots);
        repairBaseTick_ = repairSnapshotTick();
        repairBaseHistory_ = repairHash(compress(repairFrames_));
    }

    void captureHillSnapshot() {
        releaseHillSnapshot();
        auto snapshot = sim_.capture();
        if (!snapshot) {
            disableHill();
            return;
        }
        const auto bytes = snapshot->retainedBytes();
        if (!memory_.fits(bytes)) {
            disableHill();
            return;
        }
        hillSnapshot_ = std::move(snapshot);
        hillSnapshotBytes_ = bytes;
        memory_.add(bytes);
        ++stats_.liveSnapshots;
        stats_.peakSnapshots = std::max(stats_.peakSnapshots, stats_.liveSnapshots);
        phase_ = Phase::HillRestore;
    }

    void hillReset() {
        if (!sim_.reset()) {
            disableHill();
            return;
        }
        last_ = sim_.observe();
        updateProgress();
        if (last_.complete) {
            beginReplay({}, 0, 0);
        } else if (!last_.alive) {
            disableHill();
        } else {
            if (!settings_.hillFromRepair) {
                hillBest_.clear();
                hillBaseTick_ = 0;
                captureHillSnapshot();
                return;
            }
            auto const* seed = repairDeepestFrames_.size() > repairFrames_.size()
                ? &repairDeepestFrames_ : &repairFrames_;
            hillBest_ = compress(*seed);
            // The repair history includes its fatal input. Replay only the
            // surviving prefix, then start stochastic search from that live
            // snapshot instead of wasting a new hill climb from tick zero.
            hillBaseTick_ = seed->empty() ? 0 : seed->size() - 1;
            hillBest_ = truncateHillRoute(hillBest_, hillBaseTick_);
            hillTrueBest_ = hillBaseTick_;
            hillFail_ = 1;
            hillNumAway_ = 1000;
            hillCandidateIndex_ = 0;
            hillWinnerSteps_ = 0;
            hillWinnerProgress_ = 0;
            hillWinnerComplete_ = false;
            hillWinner_.clear();
            if (hillBaseTick_) {
                hillReplayIndex_ = 0;
                hillReplayOffset_ = 0;
                hillReplayTick_ = 0;
                phase_ = Phase::HillRebuildStep;
            } else {
                captureHillSnapshot();
            }
        }
    }

    void generateHillCandidate() {
        ++stats_.explored;
        bool press = (last_.heldMask & 1) != 0;
        hillInputs_.assign(1000, static_cast<std::uint8_t>(press ? 1 : 0));
        std::array<std::size_t, 30> clicks{};
        for (auto& click : clicks) click = hillRng_() % 1000;
        std::sort(clicks.begin(), clicks.end());
        for (auto position : clicks) {
            std::fill(hillInputs_.begin() + position, hillInputs_.end(), press ? 1 : 0);
            press = !press;
        }
        hillCandidateStep_ = 0;
        phase_ = Phase::HillStep;
    }

    void hillRestore() {
        if (!sim_.restore(hillSnapshot_)) {
            disableHill();
            return;
        }
        last_ = sim_.observe();
        if (last_.complete) {
            beginRouteValidation(hillBest_);
        } else if (!last_.alive) {
            disableHill();
        } else {
            generateHillCandidate();
        }
    }

    void finishHillCandidate() {
        ++hillCandidateIndex_;
        if (hillCandidateIndex_ >= 300 ||
            (hillCandidateIndex_ > 0 && hillWinnerSteps_ > 500 && hillFail_ < 1000)) {
            finishHillIteration();
        } else {
            phase_ = Phase::HillRestore;
        }
    }

    void hillStep() {
        if (hillCandidateStep_ >= hillInputs_.size() ||
            hillBaseTick_ + hillCandidateStep_ >= settings_.maxRunTicks) {
            finishHillCandidate();
            return;
        }
        if (!canStep()) return;
        last_ = sim_.step(hillInputs_[hillCandidateStep_]);
        ++hillCandidateStep_;
        updateProgress();
        const bool better = hillCandidateStep_ > hillWinnerSteps_ ||
            (hillCandidateStep_ == hillWinnerSteps_ && percent(last_.progress) > hillWinnerProgress_);
        if ((last_.alive || last_.complete) && better) {
            hillWinnerSteps_ = hillCandidateStep_;
            hillWinnerProgress_ = percent(last_.progress);
            hillWinnerComplete_ = last_.complete;
            hillWinner_.assign(hillInputs_.begin(), hillInputs_.begin() + hillCandidateStep_);
        }
        if (last_.complete || !last_.alive || hillCandidateStep_ >= hillInputs_.size() ||
            hillBaseTick_ + hillCandidateStep_ >= settings_.maxRunTicks) {
            finishHillCandidate();
        }
    }

    static Route truncateHillRoute(Route const& route, std::size_t ticks) {
        Route result;
        for (auto const& action : route) {
            if (!ticks) break;
            const auto count = static_cast<std::uint32_t>(std::min<std::size_t>(action.ticks, ticks));
            appendAction(result, action.mask, count);
            ticks -= count;
        }
        return result;
    }

    void appendHillRoute(std::size_t ticks) {
        for (auto mask : hillWinner_) {
            if (!ticks) break;
            appendAction(hillBest_, mask, 1);
            --ticks;
        }
    }

    void beginRouteValidation(Route route) {
        candidateEmpty_ = false;
        validatingHill_ = true;
        route_ = std::move(route);
        routeBytes_ = route_.capacity() * sizeof(Action);
        if (!memory_.fits(routeBytes_)) {
            finish(SearchStatus::BudgetExceeded);
            return;
        }
        memory_.add(routeBytes_);
        replayIndex_ = 0;
        replayTicks_ = 0;
        status_ = SearchStatus::Validating;
        phase_ = Phase::ReplayReset;
    }

    void finishHillIteration() {
        if (hillWinnerComplete_) {
            appendHillRoute(hillWinner_.size());
            beginRouteValidation(std::move(hillBest_));
            return;
        }
        if (hillWinnerSteps_) {
            const auto commit = std::max<std::size_t>(1, hillWinnerSteps_ * 2 / 3);
            appendHillRoute(commit);
            hillBaseTick_ += commit;
            hillTrueBest_ = std::max(hillTrueBest_, hillBaseTick_);
            hillFail_ = 0;
            hillNumAway_ = 1000;
        } else {
            const auto target = std::max<std::size_t>({
                hillBaseTick_ > hillFail_ ? hillBaseTick_ - hillFail_ : 1,
                hillTrueBest_ > hillNumAway_ ? hillTrueBest_ - hillNumAway_ : 1, 1});
            hillBest_ = truncateHillRoute(hillBest_, target);
            hillBaseTick_ = std::min(hillBaseTick_, target);
            hillFail_ += 5;
            if (hillFail_ > hillNumAway_ + 1000) {
                hillNumAway_ += 1000;
                hillFail_ = 1;
                if (hillNumAway_ > 10000) {
                    hillNumAway_ = 1000;
                    hillTrueBest_ = 0;
                    hillBest_.clear();
                    hillBaseTick_ = 0;
                }
            } else if (hillFail_ > 100) {
                hillFail_ += 50;
            }
        }
        hillWinnerSteps_ = 0;
        hillWinnerProgress_ = 0;
        hillWinnerComplete_ = false;
        hillWinner_.clear();
        hillCandidateIndex_ = 0;
        phase_ = Phase::HillRebuildReset;
    }

    void hillRebuildStep() {
        if (!canStep()) return;
        if (hillReplayIndex_ >= hillBest_.size() || hillReplayTick_ >= hillBaseTick_) {
            last_ = sim_.observe();
            if (!last_.alive) {
                disableHill();
            } else {
                captureHillSnapshot();
            }
            return;
        }
        last_ = sim_.step(hillBest_[hillReplayIndex_].mask);
        ++hillReplayTick_;
        if (++hillReplayOffset_ == hillBest_[hillReplayIndex_].ticks) {
            ++hillReplayIndex_;
            hillReplayOffset_ = 0;
        }
        if (last_.complete) {
            beginRouteValidation(std::move(hillBest_));
        } else if (!last_.alive) {
            disableHill();
        }
    }

    void updateProgress() {
        const auto value = percent(last_.progress);
        if (value > stats_.bestProgress) {
            stats_.bestProgress = value;
            stats_.bestX = last_.x;
            stats_.bestY = last_.y;
            // Beam-only runs never reach repair/hill, but their best prefix is
            // still a valid chunk seed. Capture it at every new record.
            if (parentSlot_ && (phase_ == Phase::Step || phase_ == Phase::Retain)) {
                bestBeamRoute_.clear();
                auto previous = orderedMasks_[maskIndex_];
                if (actionTicks_) bestBeamRoute_.push_back({previous, actionTicks_});
                for (auto* link = parent_.trace.get(); link; link = link->parent.get()) {
                    auto input = link->action;
                    if (!bestBeamRoute_.empty() && input.mask == previous) {
                        bestBeamRoute_.back().ticks += input.ticks;
                    } else {
                        bestBeamRoute_.push_back(input);
                    }
                    previous = input.mask;
                }
                std::reverse(bestBeamRoute_.begin(), bestBeamRoute_.end());
            }
        }
    }

    Node makeNode(std::uint32_t ticks) const {
        const auto value = percent(last_.progress);
        auto const& bucketSizes = working_->bucketSizes;
        auto bucket = value == 100.0f ? bucketSizes.size() - 1 :
            static_cast<std::size_t>((static_cast<double>(value) / 100.0) *
                                     static_cast<double>(bucketSizes.size()));
        bucket = std::min(bucket, bucketSizes.size() - 1);
        auto const phase = static_cast<std::uint8_t>(
            (last_.grounded ? 1u : 0u) |
            ((last_.heldMask & 1u) << 1) |
            static_cast<unsigned>(last_.mode) << 2);
        auto node = Node{ticks, value, last_.stateKey, bucket, phase, {}, {}, 0};
        node.hazardDist = last_.hazardDist;
        node.mode = last_.mode;
        return node;
    }

    void selectParent() {
        auto& bucketSizes = working_->bucketSizes;
        auto& frontier = working_->frontier;
        while (true) {
            if (frontier.empty()) {
                finish(hitLimit_ ? SearchStatus::BudgetExceeded : SearchStatus::Exhausted);
                return;
            }
            // Round-robin between occupied progress bands, best-first within a band.
            auto best = frontier.end();
            auto bestDistance = bucketSizes.size();
            if (settings_.deathGuidance) {
                // A death proves at least one local action wrong. Continue the
                // closest surviving sibling first, but retain every live branch
                // for the ordinary beam fallback when both actions survive.
                for (auto it = frontier.begin(); it != frontier.end(); ++it) {
                    if (!it->rescueGeneration) continue;
                    if (best == frontier.end() ||
                        it->rescueGeneration > best->rescueGeneration ||
                        (it->rescueGeneration == best->rescueGeneration &&
                         (it->rescueDistance < best->rescueDistance ||
                          (it->rescueDistance == best->rescueDistance && better(*it, *best))))) {
                        best = it;
                    }
                }
            }
            if (best == frontier.end()) {
                for (auto it = frontier.begin(); it != frontier.end(); ++it) {
                    const auto distance = it->bucket >= nextBucket_ ? it->bucket - nextBucket_ :
                        bucketSizes.size() - (nextBucket_ - it->bucket);
                    if (distance < bestDistance || (distance == bestDistance && better(*it, *best))) {
                        best = it;
                        bestDistance = distance;
                    }
                }
            }
            parent_ = std::move(*best);
            parentDeathGeneration_ = 0;
            --bucketSizes[parent_.bucket];
            frontier.erase(best);
            nextBucket_ = (parent_.bucket + 1) % bucketSizes.size();
            // The best case completes next tick, then validates the full route.
            // Prefix mode also pays to reconstruct this parent. Skip parents
            // whose minimum remaining cost cannot fit the tick budget.
            const auto required = static_cast<std::uint64_t>(parent_.ticks) *
                (settings_.prefixReplay ? 2u : 1u) + 2;
            if (settings_.maxSimTicks - stats_.simulatedTicks < required) {
                hitLimit_ = true;
                dropSnapshot(parent_);
                parent_ = {};
                continue;
            }
            maskIndex_ = 0;
            parentSlot_ = true;
            phase_ = Phase::Restore;
            return;
        }
    }

    void beginAction() {
        // At an orb/pad the interaction branch is tried first. If it dies,
        // nextMask() still explores jump-over/no-input alternatives from the
        // same parent instead of discarding the state.
        orderedMaskCount_ = 0;
        std::size_t priorityIndex = maskCount_;
        if (last_.ringNear || last_.padNear) {
            for (std::size_t i = 0; i < maskCount_; ++i) {
                if (masks_[i] != 0) {
                    priorityIndex = i;
                    orderedMasks_[orderedMaskCount_++] = masks_[i];
                    break;
                }
            }
        }
        for (std::size_t i = 0; i < maskCount_; ++i) {
            if (i == priorityIndex) continue;
            orderedMasks_[orderedMaskCount_++] = masks_[i];
        }
        if (maskIndex_ + 1 == maskCount_) {
            dropSnapshot(parent_);
            parentSlot_ = false;
        }
        durationIndex_ = 0;
        actionTicks_ = 0;
        ++stats_.explored;
        phase_ = Phase::Step;
    }

    void discardPrefix() {
        ++stats_.prefixFailures;
        if (failureLimitReached()) {
            finish(SearchStatus::ValidationFailed);
        } else {
            nextMask();
        }
    }

    void prefixStep() {
        if (!canStep()) {
            return;
        }
        auto const& action = working_->prefix[prefixIndex_ - 1]->action;
        last_ = sim_.step(action.mask);
        if (++prefixTicks_ == action.ticks) {
            prefixTicks_ = 0;
            --prefixIndex_;
        }
        if (!last_.alive || last_.complete) {
            discardPrefix();
        } else if (prefixIndex_ == 0) {
            working_->prefix.clear();
            beginAction();
        }
    }

    void nextMask() {
        working_->prefix.clear();
        prefixLink_ = nullptr;
        if (++maskIndex_ == maskCount_) {
            parent_ = {};
            parentSlot_ = false;
            phase_ = Phase::Select;
        } else {
            phase_ = Phase::Restore;
        }
    }

    bool canStep() {
        if (stats_.simulatedTicks == settings_.maxSimTicks) {
            finish(SearchStatus::BudgetExceeded);
            return false;
        }
        ++stats_.simulatedTicks;
        return true;
    }

    // Remember the deepest death of this search so the UI can log what the
    // search is actually stuck on. Ticks count from reset in every phase.
    void recordDeath(std::uint32_t routeTick) {
        if (last_.alive || routeTick < stats_.lastDeathTick) return;
        stats_.lastDeathTick = routeTick;
        stats_.lastDeathX = last_.x;
        stats_.lastDeathY = last_.y;
        stats_.lastDeathMode = last_.mode;
        stats_.lastDeathUpsideDown = last_.upsideDown;
        stats_.lastKillerId = last_.killerId;
        stats_.lastKillerX = last_.killerId >= 0 ? last_.killerX : 0.0;
        stats_.lastKillerY = last_.killerId >= 0 ? last_.killerY : 0.0;
    }

    void noteDeath(std::uint8_t mask) {
        // Prefer the engine's exact death tick over the inferred branch end.
        const auto deathTick = last_.deathTick ? last_.deathTick : parent_.ticks + actionTicks_;
        recordDeath(deathTick);
        if (!settings_.deathGuidance) return;
        const auto generation = ++deathGeneration_;
        parentDeathGeneration_ = generation;
        parentDeathTick_ = deathTick;
        parentDeathMask_ = mask;
        for (auto& node : working_->frontier) {
            if (!node.trace || node.trace->parent.get() != parent_.trace.get() ||
                node.trace->action.mask == mask) continue;
            node.rescueGeneration = generation;
            node.rescueDistance = deathTick > node.ticks ? deathTick - node.ticks : 0;
        }
    }

    void searchStep() {
        if (!canStep()) {
            return;
        }
        const auto mask = orderedMasks_[maskIndex_];
        last_ = sim_.step(mask);
        ++actionTicks_;
        updateProgress();
        if (last_.complete) {
            const auto replayTicks = static_cast<std::uint64_t>(parent_.ticks) + actionTicks_;
            if (replayTicks <= settings_.maxSimTicks - stats_.simulatedTicks) {
                beginReplay(parent_.trace, mask, actionTicks_);
            } else {
                // A shorter alternative may still leave enough ticks for its replay.
                hitLimit_ = true;
                nextMask();
            }
        } else if (!last_.alive) {
            noteDeath(mask);
            nextMask();
        } else if (actionTicks_ == settings_.maxRunTicks - parent_.ticks) {
            hitLimit_ = true;
            nextMask();
        } else if (actionTicks_ == working_->durations[durationIndex_]) {
            phase_ = Phase::Retain;
        }
    }

    void dropSnapshot(Node& node) {
        if (node.snapshot) {
            node.snapshot.reset();
            memory_.remove(node.snapshotBytes);
            --stats_.liveSnapshots;
        }
    }

    void erase(Frontier::iterator it) {
        --working_->bucketSizes[it->bucket];
        dropSnapshot(*it);
        working_->frontier.erase(it);
    }

    Frontier::iterator worst(std::size_t bucket, bool onlyBucket) {
        auto const& bucketSizes = working_->bucketSizes;
        auto& frontier = working_->frontier;
        auto victim = frontier.end();
        for (auto it = frontier.begin(); it != frontier.end(); ++it) {
            if (onlyBucket && it->bucket != bucket) {
                continue;
            }
            if (victim == frontier.end() || bucketSizes[it->bucket] > bucketSizes[victim->bucket] ||
                (bucketSizes[it->bucket] == bucketSizes[victim->bucket] && !better(*it, *victim))) {
                victim = it;
            }
        }
        return victim;
    }

    // Finds the worst state of the most over-represented phase within a
    // band (excluding the incoming node's own phase). Diversity rescue:
    // ranking purely by progress and ticks systematically discards jump
    // attempts in favor of ground states that reach the same x faster —
    // and when the obstacle kills all ground states, the search stalls
    // forever (the reported 1-spike / 1.6% plateaus).
    Frontier::iterator rescueVictim(std::uint8_t phase, std::size_t bucket) {
        auto& frontier = working_->frontier;
        std::array<std::size_t, 32> counts{};
        for (auto it = frontier.begin(); it != frontier.end(); ++it)
            if (it->bucket == bucket) ++counts[it->phase & 31];
        const auto own = static_cast<std::size_t>(phase & 31);
        std::size_t bestCount = 0;
        std::uint8_t bestPhase = 0;
        for (std::size_t p = 0; p < 32; ++p) {
            if (p == own || counts[p] <= bestCount) continue;
            bestCount = counts[p];
            bestPhase = static_cast<std::uint8_t>(p);
        }
        if (bestCount == 0) return frontier.end();
        Frontier::iterator victim = frontier.end();
        for (auto it = frontier.begin(); it != frontier.end(); ++it) {
            if (it->bucket != bucket || (it->phase & 31) != bestPhase) continue;
            if (victim == frontier.end() || !better(*it, *victim)) victim = it;
        }
        return victim;
    }

    void retain(Node node) {
        auto& bucketSizes = working_->bucketSizes;
        auto& frontier = working_->frontier;
        // A static per-band cap starves the search early: until the first
        // 6.25% every state lands in one band, leaving only beamWidth live
        // alternatives while the whole snapshot budget stays unused. Spread
        // the budget over the occupied bands instead — but keep it bounded:
        // unbounded growth made capture/restore costs explode (the reported
        // freeze), so a band never holds more than 48 live states.
        std::size_t occupied = 0;
        for (auto size : bucketSizes) occupied += size != 0 ? 1 : 0;
        if (bucketSizes[node.bucket] == 0) ++occupied;
        auto const bandCap = occupied != 0
            ? std::max(settings_.beamWidth,
                std::min<std::size_t>(settings_.maxSnapshots / occupied, 48))
            : settings_.beamWidth;
        if (bucketSizes[node.bucket] >= bandCap) {
            auto victim = worst(node.bucket, true);
            if (better(node, *victim)) {
                erase(victim);
            } else {
                // Diversity rescue: a physically distinct state must not be
                // discarded in favor of same-phase states that all die at
                // the same obstacle.
                auto rescue = rescueVictim(node.phase, node.bucket);
                if (rescue == frontier.end()) return;
                erase(rescue);
            }
        }
        const auto retained = settings_.prefixReplay ?
            frontier.size() + (parentSlot_ ? 1u : 0u) : stats_.liveSnapshots;
        if (retained == settings_.maxSnapshots) {
            hitLimit_ = true;
            auto victim = worst(node.bucket, false);
            if (victim == frontier.end()) {
                return; // The active parent still needs its snapshot.
            }
            const auto victimCount = bucketSizes[victim->bucket];
            const auto candidateCount = bucketSizes[node.bucket];
            // At capacity, preserve populated bands where possible.
            if (victimCount <= candidateCount + 1 && !better(node, *victim)) {
                return;
            }
            erase(victim);
        }

        if (node.ticks != 0) {
            node.trace = std::allocate_shared<Trace>(std::pmr::polymorphic_allocator<Trace>{&memory_},
                parent_.trace, Action{orderedMasks_[maskIndex_], actionTicks_});
        }
        if (settings_.deathGuidance && deathGeneration_ &&
            parentDeathGeneration_ == deathGeneration_ && orderedMasks_[maskIndex_] != parentDeathMask_) {
            node.rescueGeneration = deathGeneration_;
            node.rescueDistance = parentDeathTick_ > node.ticks ? parentDeathTick_ - node.ticks : 0;
        }
        // Reserve the node before capture. Count the temporary capture in the
        // peak too. Its byte estimate is available only after capture.
        auto& captured = frontier.emplace_back(std::move(node));
        if (settings_.prefixReplay) {
            ++bucketSizes[captured.bucket];
            return;
        }
        captured.snapshot = sim_.capture();
        if (!captured.snapshot) {
            finish(SearchStatus::SimulatorError);
            return;
        }
        stats_.peakSnapshots = std::max(stats_.peakSnapshots, stats_.liveSnapshots + 1);
        captured.snapshotBytes = captured.snapshot->retainedBytes();
        if (!memory_.fits(captured.snapshotBytes)) {
            hitLimit_ = true;
            frontier.pop_back();
            return;
        }
        memory_.add(captured.snapshotBytes);
        ++stats_.liveSnapshots;
        ++bucketSizes[captured.bucket];
    }

    void beginReplay(std::shared_ptr<Trace> trace, std::uint8_t mask, std::uint32_t ticks) {
        // Validation resets the simulator, but untried parent masks still need
        // their snapshot or trace after a rejected candidate.
        validatingHill_ = false;
        candidateEmpty_ = ticks == 0 && !trace;
        working_->prefix.clear();
        prefixLink_ = nullptr;
        // Count the merged runs first, then allocate the result once. The path
        // remains in reverse parent order until the candidate is complete.
        std::size_t runs = ticks != 0 ? 1 : 0;
        auto previous = mask;
        for (auto* link = trace.get(); link; link = link->parent.get()) {
            if (link->action.mask != previous) {
                ++runs;
                previous = link->action.mask;
            }
        }
        if (runs > route_.max_size() || !memory_.fits(runs * sizeof(Action))) {
            finish(SearchStatus::BudgetExceeded);
            return;
        }
        route_.reserve(runs);
        const auto bytes = route_.capacity() * sizeof(Action);
        if (!memory_.fits(bytes)) {
            Route{}.swap(route_);
            finish(SearchStatus::BudgetExceeded);
            return;
        }
        routeBytes_ = bytes;
        memory_.add(routeBytes_);
        if (ticks != 0) {
            route_.push_back({mask, ticks});
        }
        for (auto* link = trace.get(); link; link = link->parent.get()) {
            auto input = link->action;
            if (!route_.empty() && route_.back().mask == input.mask) {
                route_.back().ticks += input.ticks;
            } else {
                route_.push_back(input);
            }
        }
        std::reverse(route_.begin(), route_.end());
        for (auto const& rejected : working_->rejected) {
            if (rejected.size() == route_.size() &&
                std::equal(rejected.begin(), rejected.end(), route_.begin())) {
                ++stats_.dedupSkipped;
                resumeSearch();
                return;
            }
        }
        status_ = SearchStatus::Validating;
        phase_ = Phase::ReplayReset;
    }

    bool failureLimitReached() const {
        return stats_.rejectedCandidates + stats_.prefixFailures >=
            settings_.maxValidationFailures;
    }

    void resumeSearch() {
        Route{}.swap(route_);
        memory_.remove(routeBytes_);
        routeBytes_ = 0;
        replayIndex_ = 0;
        replayTicks_ = 0;
        verified_ = false;
        status_ = SearchStatus::Running;
        nextMask();
    }

    void fallbackToBeam() {
        // A rejected hill-climb candidate has no beam parent to resume from.
        // Restart the ordinary beam cleanly instead of restoring empty state.
        Route{}.swap(route_);
        memory_.remove(routeBytes_);
        routeBytes_ = 0;
        replayIndex_ = 0;
        replayTicks_ = 0;
        verified_ = false;
        hillDisabled_ = true;
        releaseHillSnapshot();
        status_ = SearchStatus::Running;
        phase_ = Phase::Ready; // Ready -> Reset -> Observe -> Root -> beam search
    }

    void discardCandidate() {
        ++stats_.rejectedCandidates;
        if (validatingHill_) {
            validatingHill_ = false;
            if (failureLimitReached()) {
                finish(SearchStatus::ValidationFailed);
            } else {
                fallbackToBeam();
            }
            return;
        }
        if (candidateEmpty_ || failureLimitReached()) {
            finish(SearchStatus::ValidationFailed);
            return;
        }
        if (working_->rejected.size() == settings_.maxRejectedRoutes) {
            finish(SearchStatus::BudgetExceeded);
            return;
        }
        auto& rejected = working_->rejected.emplace_back();
        rejected.assign(route_.begin(), route_.end());
        resumeSearch();
    }

    void replayStep() {
        if (!canStep()) {
            return;
        }
        auto const& action = route_[replayIndex_];
        last_ = sim_.step(action.mask);
        if (++replayTicks_ == action.ticks) {
            replayTicks_ = 0;
            ++replayIndex_;
        }
        const bool atEnd = replayIndex_ == route_.size();
        if (last_.complete && atEnd) {
            verified_ = true;
        } else if (last_.complete || !last_.alive || atEnd) {
            discardCandidate();
        }
    }

    void releaseRepairReservation() {
        if (!repairReservedBytes_) return;
        memory_.remove(repairReservedBytes_);
        repairReservedBytes_ = 0;
    }

    void clearWorking() {
        releaseRepairReservation();
        releaseRepairBaseSnapshot();
        releaseHillSnapshot();
        stats_.repairActive = false;
        stats_.repairQueueSize = 0;
        if (working_) {
            for (auto& node : working_->frontier) {
                dropSnapshot(node);
            }
            working_.reset();
        }
        dropSnapshot(parent_);
        parent_ = {};
    }

    void finish(SearchStatus status) {
        clearWorking();
        if (status != SearchStatus::Solved) {
            Route{}.swap(route_);
            memory_.remove(routeBytes_);
            routeBytes_ = 0;
        }
        status_ = status;
    }

    Simulator& sim_;
    SearchSettings settings_;
    SearchStats stats_;
    MemoryBudget memory_;
    std::optional<Working> working_;
    Node parent_;
    std::array<std::uint8_t, 36> masks_{};
    std::array<std::uint8_t, 36> orderedMasks_{};
    std::size_t maskCount_ = 0;
    std::size_t orderedMaskCount_ = 0;
    std::size_t maskIndex_ = 0;
    std::size_t nextBucket_ = 0;
    std::size_t durationIndex_ = 0;
    std::uint32_t actionTicks_ = 0;
    Trace const* prefixLink_ = nullptr;
    std::size_t prefixIndex_ = 0;
    std::uint32_t prefixTicks_ = 0;
    bool parentSlot_ = false;
    bool candidateEmpty_ = false;
    bool validatingHill_ = false;
    Route repairCandidate_;
    Route repairTail_;
    std::vector<Route> repairQueue_;
    std::unordered_set<std::uint64_t> repairAttempted_;
    std::vector<std::uint8_t> repairFrames_;
    std::vector<std::uint8_t> repairDeepestFrames_;
    std::vector<RepairCheckpoint> repairCheckpoints_;
    std::unordered_map<std::uint64_t, std::size_t> repairRollbackSkips_;
    std::uint64_t repairBestOutcomeKey_ = 0;
    std::size_t repairBacktracks_ = 0;
    std::vector<bool> repairGroundedFrames_;
    std::vector<bool> repairBestGroundedFrames_;
    std::size_t repairReservedBytes_ = 0;
    std::size_t repairIndex_ = 0;
    std::size_t repairQueueIndex_ = 0;
    std::size_t repairAttempts_ = 0;
    std::size_t repairSinceImprove_ = 0;
    std::uint32_t repairMultiRound_ = 0;
    std::uint32_t repairContactTick_ = 0;
    std::uint32_t repairTouchTick_ = 0;
    std::uint32_t repairBestContactTick_ = 0;
    std::uint32_t repairBestTouchTick_ = 0;
    std::uint32_t repairPrevTick_ = 0;
    std::shared_ptr<Snapshot> repairBaseSnapshot_;
    std::size_t repairBaseSnapshotBytes_ = 0;
    std::uint32_t repairBaseTick_ = 0;
    std::uint64_t repairBaseHistory_ = 0;
    std::uint64_t repairBaseHash_ = 0;
    bool repairUsedSnapshot_ = false;
    bool repairSnapshotsDisabled_ = false;
    bool repairConfirmFullReplay_ = false;
    std::uint32_t repairEditTick_ = 0;
    std::uint32_t repairEditRun_ = 0;
    std::uint8_t repairEditMask_ = 0;
    double repairPrevX_ = 0.0;
    static constexpr std::size_t MaxRepairRouteActions = 2048;
    // Measured units per tick. 1x speed moves about 1.3 units per 240-Hz tick.
    static constexpr float DefaultSpeedX = 1.3f;
    float repairSpeedX_ = DefaultSpeedX;
    std::uint32_t repairOffset_ = 0;
    std::uint32_t repairTick_ = 0;
    std::uint32_t repairBestTick_ = 0;
    std::uint32_t repairStagnationTicks_ = 0;
    float repairBestProgress_ = -1.f;
    float repairAttemptBestProgress_ = -1.f;
    double repairAttemptBestX_ = -std::numeric_limits<double>::infinity();
    Route hillBest_;
    std::shared_ptr<Snapshot> hillSnapshot_;
    std::size_t hillSnapshotBytes_ = 0;
    std::vector<std::uint8_t> hillInputs_;
    std::vector<std::uint8_t> hillWinner_;
    std::size_t hillBaseTick_ = 0;
    std::size_t hillCandidateStep_ = 0;
    std::size_t hillCandidateIndex_ = 0;
    std::size_t hillWinnerSteps_ = 0;
    std::size_t hillTrueBest_ = 0;
    std::size_t hillNumAway_ = 1000;
    std::size_t hillReplayIndex_ = 0;
    std::size_t hillReplayTick_ = 0;
    std::uint32_t hillReplayOffset_ = 0;
    std::uint32_t hillFail_ = 1;
    std::mt19937 hillRng_{0x7152719u};
    float hillWinnerProgress_ = 0;
    bool hillWinnerComplete_ = false;
    bool hillDisabled_ = false;
    float repairFlightAnchorY_ = 0.f;
    std::uint8_t repairLastMode_ = 0;
    std::uint64_t deathGeneration_ = 0;
    std::uint64_t parentDeathGeneration_ = 0;
    std::uint32_t parentDeathTick_ = 0;
    std::uint8_t parentDeathMask_ = 0;
    Observation last_;
    // Plain vector storage: no PMR trace retention, so the memory assertions
    // stay exact on every terminal status, including BudgetExceeded.
    Route bestBeamRoute_;
    SearchStatus status_ = SearchStatus::Running;
    Phase phase_ = Phase::Ready;
    Milliseconds spent_{};
    bool hitLimit_ = false;
    bool verified_ = false;
    Route route_;
    std::size_t routeBytes_ = 0;
    std::size_t replayIndex_ = 0;
    std::uint32_t replayTicks_ = 0;
};

Search::Search(Simulator& simulator, SearchSettings settings)
    : impl_(std::make_unique<Impl>(simulator, std::move(settings))) {}
Search::~Search() = default;

SearchStatus Search::pump(std::chrono::milliseconds maxSlice) {
    return impl_->pump(maxSlice, UINT64_MAX);
}
SearchStatus Search::pump(std::size_t tickBudget) {
    return impl_->pump(Milliseconds::max(), tickBudget);
}
void Search::cancel() { impl_->cancel(); }
SearchStatus Search::status() const noexcept { return impl_->status(); }
SearchStats const& Search::stats() const noexcept { return impl_->stats(); }
Route const& Search::solution() const noexcept { return impl_->solution(); }
Route Search::bestRoute() const { return impl_->bestRoute(); }

} // namespace pilot
