#include "Autopilot.hpp"
#include "GameSession.hpp"
#include "DebugOverlay.hpp"
#include "Compatibility.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/PlayerObject.hpp>
#include <memory>
#include <utility>

using namespace geode::prelude;

namespace pilot {
namespace {
    enum class Phase { Claimed, Resetting, Waiting, Running, Complete };
    struct Prepared {
        Ref<GJGameLevel> level;
        SavedRoute route;
        std::uint64_t generation = 0;
        bool clickBetweenSteps = false;
        bool clickOnSteps = false;
        std::vector<double> pathX; // Expected player x per route tick (pathX[0] = spawn).
        std::vector<double> pathY;
    };
    struct Controller {
        PlayLayer* layer = nullptr; // Native scene owns it, never GameSession.
        Prepared prepared;
        RouteCursor cursor;
        Phase phase = Phase::Claimed;
        std::uint8_t held = 0;
        unsigned traces = 0;
        SubstepAccumulator substeps; // One route tick per physics substep.
        bool resetSeen = false;
        bool divergenceLogged = false;
        DebugOverlay* overlay = nullptr; // Owned by the native object layer.
    };
    // Explicitly cleared by the pre-purge hook, never from DLL teardown.
    auto& s_page = *new Ref<LevelInfoLayer>;
    std::uint64_t s_generation = 0;
    auto& s_ready = *new std::optional<Prepared>;
    auto& s_armed = *new std::optional<Prepared>;
    auto& s_controller = *new std::unique_ptr<Controller>;
    NativeLaunchRequest s_launchRequest;
    // Record policy belongs to the whole claimed native scene, not just the
    // active controller: completion, death and native quit must not change it.
    PlayLayer* s_statsLayer = nullptr;
    bool s_statsSaveRecords = false;
    bool s_injecting = false;

    // CBF/COS are supported: the study simulation runs with the same settings
    // as the real play, so their flags must simply agree with the route. The
    // initial claimed reset predates native initialization of those two flags.
    bool compatible(PlayLayer* layer, Prepared const& prepared, bool checkInputSteps = true) {
        return !layer->m_isPracticeMode && !layer->m_isTestMode &&
            !layer->m_startPosObject && !layer->m_useReplay &&
            (!checkInputSteps ||
                (layer->m_clickBetweenSteps == prepared.clickBetweenSteps &&
                 layer->m_clickOnSteps == prepared.clickOnSteps));
    }

    void applyMask(Controller& controller, std::uint8_t mask, bool force = false) {
        auto layer = controller.layer;
        if (!layer->m_player1) return;
        s_injecting = true;
        for (unsigned i = 0; i < 6; ++i) {
            bool down = (mask & (1u << i)) != 0;
            if (force || down != ((controller.held & (1u << i)) != 0)) {
                layer->handleButton(down, static_cast<int>(i % 3) + 1, i < 3);
            }
        }
        s_injecting = false;
        controller.held = mask;
    }

    void stop(char const* reason, bool invalidate) {
        if (!s_controller) return;
        auto& controller = *s_controller;
        if (controller.overlay) {
            controller.overlay->detach();
            controller.overlay = nullptr;
        }
        applyMask(controller, 0, true);
        controller.layer->m_queuedButtons.clear();
        log::info("Native autopilot stopped at tick {}: {}", controller.cursor.tick(), reason);
        if (invalidate) forgetRoute(controller.prepared.level);
        s_controller.reset();
    }
}

void registerAutopilotPage(LevelInfoLayer* page) {
    if (s_page == page) return;
    s_page = page;
    ++s_generation;
    s_ready.reset();
    s_armed.reset();
    s_launchRequest.cancel();
}

void clearAutopilotPage(LevelInfoLayer* expected) {
    if (s_page != expected) return;
    s_page = nullptr;
    ++s_generation;
    s_ready.reset();
    s_armed.reset();
    s_launchRequest.cancel();
}

bool readyRoute(GJGameLevel* level, SavedRoute const& route, PlayLayer const* studyLayer) {
    if (!automationAvailable()) {
        s_ready.reset();
        s_armed.reset();
        s_launchRequest.cancel();
        return false;
    }
    if (!s_page || !level || !route.seed || s_page->m_level != level || !isSessionHost(s_page) ||
        level->m_levelString.empty() || route.fingerprint != levelFingerprint(level)) return false;
    if (!studyLayer) return false;
    RouteCursor validation;
    if (!validation.prepare(route.actions, route.ticks)) return false;
    // The studied flags come from the hidden layer's own native init — the
    // same code path the real play uses — so they mirror it exactly.
    s_ready = Prepared{level, route, s_generation,
        studyLayer->m_clickBetweenSteps, studyLayer->m_clickOnSteps,
        route.pathX, route.pathY};
    return true;
}

namespace {
bool armPreparedRoute(LevelInfoLayer* page) {
    s_armed.reset();
    if (!automationAvailable() || !s_ready || !page || s_page != page || !isSessionHost(page) || page->m_isBusy ||
        s_ready->generation != s_generation || s_ready->level != page->m_level ||
        s_ready->route.fingerprint != levelFingerprint(page->m_level)) {
        s_ready.reset();
        return false;
    }
    s_armed = std::move(s_ready);
    s_ready.reset();
    return true;
}
}

bool launchPreparedRoute(CCObject* sender) {
    if (!automationAvailable() || !s_ready || !s_page) {
        s_ready.reset();
        s_armed.reset();
        s_launchRequest.cancel();
        return false;
    }
    auto page = s_page; // Keep alive across the native scene transition.
    releaseSession(); // Close before PlayLayer creation changes native globals.
    bool accepted = false;
    struct CancelIfFailed {
        bool& accepted;
        ~CancelIfFailed() { if (!accepted) s_armed.reset(); }
    } cancel{accepted};
    accepted = s_launchRequest.run(globedLoaded(), [&] {
        // Recheck page identity after teardown. Native onPlay queues creation
        // across several frames; claim authorization opens only in playStep3.
        if (!armPreparedRoute(page)) return false;
        log::info("Native autopilot launch, page generation {}", s_generation);
        page->onPlay(sender); // Native checks, download/music flow and scene creation.
        // A warning/download that did not start native loading is not an
        // accepted autoplay request. Its later confirmation stays manual.
        return page->m_isBusy;
    });
    return accepted;
}

void onNativePlay(LevelInfoLayer* page) {
    if (s_page != page) return;
    s_launchRequest.onPlay();
    if (!s_launchRequest.pending()) s_armed.reset();
}

void autopilotNativePlayStep(LevelInfoLayer* page, std::function<void()> const& createScene) {
    // This native stage creates the real PlayLayer, after onPlay's queued
    // actions. Unrelated scenes and ordinary Play never receive claim access.
    if (!automationAvailable() || !s_armed || !page || s_page != page || !isSessionHost(page) ||
        s_armed->generation != s_generation || s_armed->level != page->m_level ||
        s_armed->route.fingerprint != levelFingerprint(page->m_level)) {
        s_launchRequest.cancel();
    }
    struct Disarm {
        ~Disarm() { s_armed.reset(); }
    } disarm;
    if (!s_launchRequest.claimDuring(globedLoaded(), createScene)) createScene();
}

void disarmAutopilot(char const* reason) {
    s_ready.reset();
    s_armed.reset();
    s_launchRequest.cancel();
    stop(reason, false);
}

void shutdownAutopilot() {
    disarmAutopilot("game shutdown before director purge");
    s_page = nullptr;
    s_statsLayer = nullptr;
    s_statsSaveRecords = false;
}

bool withNativeResetSeed(PlayLayer* layer, std::uint64_t seed,
                         std::function<void()> const& reset) {
    if (!layer) return false;
    if (!seed) {
        reset();
        return false;
    }
    // resetLevel 0x518eec uses replayRandSeed iff useReplay is true, then
    // writes both layer RNG and native global RNG before resetting objects.
    // No checkpoints/practice flags or native replay commands are installed.
    bool replay = layer->m_useReplay;
    auto replaySeed = layer->m_replayRandSeed;
    layer->m_replayRandSeed = seed;
    layer->m_useReplay = true;
    struct Restore {
        PlayLayer* layer;
        bool replay;
        std::uint64_t seed;
        ~Restore() { layer->m_useReplay = replay; layer->m_replayRandSeed = seed; }
    } restore{layer, replay, replaySeed};
    reset();
    bool matched = layer->m_recordSeed == seed;
    if (!matched) log::warn("Native reset seed mismatch: expected {}, recorded {}", seed, layer->m_recordSeed);
    return matched;
}

bool claimAutopilot(PlayLayer* layer, GJGameLevel* level) {
    if (!s_launchRequest.mayClaim(globedLoaded())) {
        s_armed.reset();
        return false;
    }
    if (GameSession::constructing() || !s_armed) return false;
    auto prepared = std::move(*s_armed);
    s_armed.reset(); // One shot: even a nonmatching real init cannot retain it.
    if (!s_page || prepared.generation != s_generation || s_page->m_level != level ||
        prepared.level != level || prepared.route.fingerprint != levelFingerprint(level)) return false;
    stop("replaced by a new native play", false);
    // Input-step flags are NOT compared here: claim runs before the native
    // init reads the game variables into this layer, so its flags are still
    // constructor defaults. compatible() re-checks them at setup time, when
    // they are initialized.
    auto controller = std::make_unique<Controller>();
    controller->layer = layer;
    controller->prepared = std::move(prepared);
    if (!controller->cursor.prepare(controller->prepared.route.actions, controller->prepared.route.ticks)) return false;
    s_statsLayer = layer;
    s_statsSaveRecords = Mod::get()->getSettingValue<bool>("save-records");
    log::info("Native autoplay record policy: {}.", s_statsSaveRecords ? "save records" : "do not save records");
    s_controller = std::move(controller);
    return true;
}

bool autopilotOwns(GJBaseGameLayer* layer) {
    return s_controller && s_controller->layer == layer && s_controller->phase != Phase::Complete;
}
bool autopilotInjecting() { return s_injecting; }
bool autopilotStatsSuppressed() { return s_statsLayer && !s_statsSaveRecords; }
void autopilotAfterNativeExit(PlayLayer* layer) {
    if (s_statsLayer != layer) return;
    s_statsLayer = nullptr;
    s_statsSaveRecords = false;
}

void autopilotSetup(PlayLayer* layer) {
    if (!autopilotOwns(layer)) return;
    if (!compatible(layer, s_controller->prepared)) {
        log::warn("Autopilot dropped: practice {}, test {}, startPos {}, replay {}, CBF {} vs studied {}, COS {} vs studied {}.",
            layer->m_isPracticeMode, layer->m_isTestMode, layer->m_startPosObject != nullptr,
            layer->m_useReplay,
            layer->m_clickBetweenSteps, s_controller->prepared.clickBetweenSteps,
            layer->m_clickOnSteps, s_controller->prepared.clickOnSteps);
        stop("practice, start position, replay or changed input-step settings are incompatible", false);
        return;
    }
    if (!s_controller->resetSeen) stop("native setup did not pass the seeded full-reset hook", false);
}

void autopilotReset(PlayLayer* layer, std::function<void()> const& reset) {
    if (!s_controller || s_controller->layer != layer) { reset(); return; }
    auto& controller = *s_controller;
    const bool initialClaimedReset = controller.phase == Phase::Claimed;
    // During the initial native init CBF/COS still contain constructor
    // defaults. Normal-mode protections stay active; setupHasCompleted makes
    // the authoritative input-step comparison after native initialization.
    if (!compatible(layer, controller.prepared, !initialClaimedReset)) {
        stop("restart is not a compatible normal-mode full reset", false);
        reset();
        return;
    }
    controller.phase = Phase::Resetting;
    controller.substeps.reset();
    applyMask(controller, 0, true);
    layer->m_queuedButtons.clear();
    controller.cursor.rewind();
    controller.traces = 0;
    bool matched = withNativeResetSeed(layer, controller.prepared.route.seed, reset);
    if (!s_controller || s_controller->layer != layer) return;
    if (!matched) { stop("native reset did not retain the validated seed", true); return; }
    controller.resetSeen = true;
    controller.phase = Phase::Waiting;
    log::info("Native autopilot seeded full reset: seed={}, recorded={}",
        controller.prepared.route.seed, layer->m_recordSeed);
}

void autopilotBeforeTick(GJBaseGameLayer* base, float dt, bool half, bool last) {
    if (!autopilotOwns(base)) return;
    auto& controller = *s_controller;
    auto layer = controller.layer;
    if (controller.phase == Phase::Claimed || controller.phase == Phase::Resetting) return;
    if (!compatible(layer, controller.prepared)) { stop("native input/physics mode changed", false); return; }
    if (layer->m_isPaused || !layer->m_started || layer->m_playerDied ||
        !layer->m_player1 || layer->m_player1->m_isDead) return;
    if (layer->m_levelEndAnimationStarted) { autopilotCompleted(layer); return; }
    if (!isCompatiblePhysicsTick(dt, half, last)) {
        stop("native physics boundary is not the validated 240-Hz step", true);
        return;
    }
    // One route tick per physics substep (1/240 s), not per update frame:
    // a full substep is one tick, two half substeps make one tick. This is
    // what keeps the real run aligned with the study's trajectory.
    if (controller.substeps.shouldInject(half)) {
        auto mask = controller.cursor.mask();
        if (!mask) { stop("route exhausted without genuine native completion", true); return; }
        layer->m_queuedButtons.clear(); // Scope strictly to this real controller.
        applyMask(controller, *mask);
        controller.phase = Phase::Running;
        if (!controller.overlay && Mod::get()->getSettingValue<bool>("debug-overlay")) {
            controller.overlay = DebugOverlay::attach(layer,
                controller.prepared.pathX, controller.prepared.pathY);
        }
        if (controller.overlay) controller.overlay->setTick(controller.cursor.tick());
        // Compare the real position with the study's trajectory: index t holds
        // the expected position after t route ticks, i.e. exactly now.
        if (auto player = layer->m_player1) {
            auto tick = controller.cursor.tick();
            float actualX = player->getPositionX();
            float actualY = player->getPositionY();
            if (tick < controller.prepared.pathX.size()) {
                double expectedX = controller.prepared.pathX[tick];
                double expectedY = controller.prepared.pathY[tick];
                double dx = actualX - expectedX;
                double dy = actualY - expectedY;
                if (!controller.divergenceLogged &&
                    (std::fabs(dx) > .5f || std::fabs(dy) > .5f)) {
                    controller.divergenceLogged = true;
                    log::warn("Route divergence at tick {}: expected ({:.1f}, {:.1f}), actual ({:.1f}, {:.1f}), dx {:.1f} dy {:.1f}.",
                        tick, expectedX, expectedY, actualX, actualY, dx, dy);
                }
                // Desync insurance: never keep driving a route the real run no
                // longer follows. Invalidate it so the next study re-searches.
                if (std::fabs(dx) > 8.f || std::fabs(dy) > 8.f) {
                    stop("route diverged from the studied trajectory; cached route invalidated", true);
                    return;
                }
            }
            if (controller.traces++ < 3) {
                log::info("Native boundary tick={} dt={} half={} last={} mask={} expected=({}{:.1f}, {:.1f}) actual=({:.1f}, {:.1f})",
                    tick, dt, half, last, static_cast<int>(*mask),
                    tick < controller.prepared.pathX.size() ? "" : "no path ",
                    tick < controller.prepared.pathX.size() ? controller.prepared.pathX[tick] : 0.f,
                    tick < controller.prepared.pathY.size() ? controller.prepared.pathY[tick] : 0.f,
                    actualX, actualY);
            }
        }
    }
    if (controller.substeps.advance(half)) controller.cursor.consume();
}

void autopilotDied(PlayLayer* layer) {
    if (!autopilotOwns(layer) || s_controller->phase != Phase::Running) return;
    auto& controller = *s_controller;
    auto tick = controller.cursor.tick();
    if (controller.layer->m_player1) {
        float actualX = controller.layer->m_player1->getPositionX();
        float actualY = controller.layer->m_player1->getPositionY();
        std::string expected = tick < controller.prepared.pathX.size()
            ? fmt::format("expected ({:.1f}, {:.1f})", controller.prepared.pathX[tick], controller.prepared.pathY[tick])
            : "no expected path";
        log::warn("Autopilot died at route tick {}: actual ({:.1f}, {:.1f}), {}.",
            tick, actualX, actualY, expected);
    }
    stop("genuine native death; cached route invalidated", true);
}

void autopilotCompleted(PlayLayer* layer) {
    if (!autopilotOwns(layer) || s_controller->phase != Phase::Running) return;
    auto& controller = *s_controller;
    applyMask(controller, 0, true);
    layer->m_queuedButtons.clear();
    if (controller.overlay) {
        controller.overlay->detach();
        controller.overlay = nullptr;
    }
    controller.phase = Phase::Complete;
    log::info("Native completion at route tick {}; native end animation/statistics remain enabled", controller.cursor.tick());
}

void autopilotQuit(PlayLayer* layer) {
    if (s_controller && s_controller->layer == layer) stop("native scene exit", false);
}

} // namespace pilot
