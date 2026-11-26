#include "Search.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <list>
#include <memory_resource>
#include <new>
#include <optional>
#include <stdexcept>
#include <utility>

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

    bool fits(std::size_t bytes) const { return bytes <= limit_ - stats_.memoryBytes; }
    void add(std::size_t bytes) {
        stats_.memoryBytes += bytes;
        stats_.peakMemoryBytes = std::max(stats_.peakMemoryBytes, stats_.memoryBytes);
    }
    void remove(std::size_t bytes) { stats_.memoryBytes -= bytes; }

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
};

bool better(Node const& first, Node const& second) {
    if (first.progress != second.progress) {
        return first.progress > second.progress;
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
            repairCandidate_ = {};
            phase_ = Phase::RepairReset;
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
                const Milliseconds elapsed = Clock::now() - start;
                if (spent_ + elapsed >= settings_.maxWallTime) {
                    finish(SearchStatus::BudgetExceeded);
                    break;
                }
                if (verified_) {
                    finish(SearchStatus::Solved);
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

    enum class Phase { RepairReset, RepairObserve, RepairStep,
                       Ready, Reset, Observe, Root, Select, Restore, PrefixBuild,
                       PrefixReset, PrefixObserve, PrefixStep, Step, Retain,
                       ReplayReset, ReplayObserve, ReplayStep };

    bool work() {
        switch (phase_) {
        case Phase::RepairReset:
            if (!sim_.reset()) {
                finish(SearchStatus::SimulatorError);
            } else {
                phase_ = Phase::RepairObserve;
            }
            break;
        case Phase::RepairObserve:
            last_ = sim_.observe();
            updateProgress();
            repairFlightAnchorY_ = static_cast<float>(last_.y);
            repairLastMode_ = last_.mode;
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

    void beginNextRepair() {
        if (repairQueueIndex_ == repairQueue_.size() ||
            repairAttempts_ >= settings_.maxRepairAttempts || repairBestTick_ > 4096) {
            // The bounded local strategy did not solve this level. Leave its
            // temporary routes behind and continue with the ordinary beam.
            repairQueue_.clear();
            repairAttempted_.clear();
            repairCandidate_.clear();
            repairTail_.clear();
            repairFrames_.clear();
            phase_ = Phase::Ready;
            return;
        }
        repairCandidate_ = std::move(repairQueue_[repairQueueIndex_++]);
        repairTail_.clear();
        repairAttempted_.push_back(repairCandidate_);
        ++repairAttempts_;
        ++stats_.explored;
        repairIndex_ = 0;
        repairOffset_ = 0;
        repairTick_ = 0;
        phase_ = Phase::RepairReset;
    }

    void enqueueRepair(Route candidate) {
        if (candidate.empty() || candidate == repairCandidate_ ||
            std::find(repairAttempted_.begin(), repairAttempted_.end(), candidate) != repairAttempted_.end() ||
            std::find(repairQueue_.begin() + repairQueueIndex_, repairQueue_.end(), candidate) != repairQueue_.end()) {
            return;
        }
        repairQueue_.push_back(std::move(candidate));
    }

    void generateRepairs() {
        // Start with the usual jump lead, then widen the window. Offset zero
        // changes the fatal tick itself; larger offsets act before it.
        std::vector<std::uint32_t> offsets{32, 40, 48, 52, 56, 60, 64, 72, 80, 96, 24, 16, 8, 4, 0};
        for (std::uint32_t offset = 1; offset <= 128; ++offset) {
            if (std::find(offsets.begin(), offsets.end(), offset) == offsets.end()) {
                offsets.push_back(offset);
            }
        }
        const std::array<std::uint32_t, 11> durations{32, 16, 8, 24, 4, 48, 64, 1, 2, 12, repairBestTick_};
        for (auto offset : offsets) {
            if (offset >= repairBestTick_) continue;
            const auto start = repairBestTick_ - offset - 1;
            for (std::size_t maskIndex = 0; maskIndex < maskCount_; ++maskIndex) {
                const auto mask = masks_[maskIndex];
                for (auto duration : durations) {
                    auto frames = repairFrames_;
                    const auto end = std::min<std::uint32_t>(repairBestTick_, start + duration);
                    std::fill(frames.begin() + start, frames.begin() + end, mask);
                    enqueueRepair(compress(frames));
                }
            }
        }
    }

    void finishRepairCandidate() {
        auto history = repairHistory(repairTick_);
        if (last_.complete) {
            solveRepair(std::move(history));
            return;
        }
        const auto score = percent(last_.progress);
        const bool improved = score > repairBestProgress_ + .0001f ||
            (score >= repairBestProgress_ - .0001f && repairTick_ > repairBestTick_);
        if (improved) {
            repairBestProgress_ = score;
            repairBestTick_ = repairTick_;
            repairFrames_ = flatten(history);
            repairQueue_.clear();
            repairQueueIndex_ = 0;
            if (repairBestTick_ <= 4096) generateRepairs();
        }
        beginNextRepair();
    }

    std::uint8_t repairContinuationMask() const {
        if (last_.mode != 1) return 0;
        // Ship needs active altitude control, not a default release after every
        // repaired prefix. Enter a broad middle band, then damp vertical speed
        // inside it instead of repeatedly falling into the next obstacle.
        const auto target = repairFlightAnchorY_ + 120.f;
        const auto delta = target - static_cast<float>(last_.y);
        if (std::fabs(delta) > 45.f) return delta > 0.f ? 1 : 0;
        const auto velocity = static_cast<float>(last_.vy);
        if (velocity > 30.f) return 0;
        if (velocity < -30.f) return 1;
        return last_.heldMask & 1;
    }

    void repairStep() {
        if (!canStep()) return;
        if (repairTick_ >= settings_.maxRunTicks) {
            beginNextRepair();
            return;
        }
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
        if (repairIndex_ < repairCandidate_.size() &&
            ++repairOffset_ == repairCandidate_[repairIndex_].ticks) {
            ++repairIndex_;
            repairOffset_ = 0;
        }
        updateProgress();
        if (last_.complete || !last_.alive || repairTick_ >= settings_.maxRunTicks) {
            finishRepairCandidate();
        }
    }

    void updateProgress() { stats_.bestProgress = std::max(stats_.bestProgress, percent(last_.progress)); }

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
        return Node{ticks, value, last_.stateKey, bucket, phase, {}, {}, 0};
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

    void noteDeath(std::uint8_t mask) {
        if (!settings_.deathGuidance) return;
        const auto deathTick = parent_.ticks + actionTicks_;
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
        const auto mask = masks_[maskIndex_];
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
                parent_.trace, Action{masks_[maskIndex_], actionTicks_});
        }
        if (settings_.deathGuidance && deathGeneration_ &&
            parentDeathGeneration_ == deathGeneration_ && masks_[maskIndex_] != parentDeathMask_) {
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
            if (route_.back().mask == input.mask) {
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

    void discardCandidate() {
        ++stats_.rejectedCandidates;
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

    void clearWorking() {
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
    std::size_t maskCount_ = 0;
    std::size_t maskIndex_ = 0;
    std::size_t nextBucket_ = 0;
    std::size_t durationIndex_ = 0;
    std::uint32_t actionTicks_ = 0;
    Trace const* prefixLink_ = nullptr;
    std::size_t prefixIndex_ = 0;
    std::uint32_t prefixTicks_ = 0;
    bool parentSlot_ = false;
    bool candidateEmpty_ = false;
    Route repairCandidate_;
    Route repairTail_;
    std::vector<Route> repairQueue_;
    std::vector<Route> repairAttempted_;
    std::vector<std::uint8_t> repairFrames_;
    std::size_t repairIndex_ = 0;
    std::size_t repairQueueIndex_ = 0;
    std::size_t repairAttempts_ = 0;
    std::uint32_t repairOffset_ = 0;
    std::uint32_t repairTick_ = 0;
    std::uint32_t repairBestTick_ = 0;
    float repairBestProgress_ = -1.f;
    float repairFlightAnchorY_ = 0.f;
    std::uint8_t repairLastMode_ = 0;
    std::uint64_t deathGeneration_ = 0;
    std::uint64_t parentDeathGeneration_ = 0;
    std::uint32_t parentDeathTick_ = 0;
    std::uint8_t parentDeathMask_ = 0;
    Observation last_;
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

} // namespace pilot
