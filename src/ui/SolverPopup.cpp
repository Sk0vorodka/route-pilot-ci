#include "ui/SolverPopup.hpp"
#include "validation/SelfTestPopup.hpp"

#include "game/GameSession.hpp"
#include "game/Autopilot.hpp"
#include "game/Compatibility.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/ButtonSprite.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/binding/GameManager.hpp>
#include <Geode/fmod/fmod.hpp>
#include <Geode/loader/Loader.hpp>
#include <Geode/Enums.hpp>
#include <Geode/ui/ProgressBar.hpp>

#include <algorithm>
#include <cmath>
#include <exception>
#include <filesystem>
#include <sstream>
#include <utility>

using namespace geode::prelude;
using namespace std::chrono_literals;

namespace pilot {
namespace {

constexpr float PopupWidth = 340.f;
constexpr float PopupHeight = 216.f;
constexpr float Center = PopupWidth / 2.f;
constexpr ccColor3B Accent{110, 233, 255};
constexpr ccColor3B Muted{213, 224, 239};

CCLabelBMFont* addLabel(CCNode* parent, char const* text, CCPoint position,
                        float scale, ccColor3B color = {255, 255, 255},
                        char const* font = "bigFont.fnt") {
    auto label = CCLabelBMFont::create(text, font);
    label->setPosition(position);
    label->setScale(scale);
    label->setColor(color);
    parent->addChild(label, 1);
    return label;
}

CCMenuItemSpriteExtra* addButton(CCMenu* menu, char const* text, char const* id,
                                char const* bg, float x, CCObject* target,
                                SEL_MenuHandler callback) {
    auto sprite = ButtonSprite::create(text, 84, 0, .54f, true, "bigFont.fnt", bg, 32.f);
    if (!sprite) return nullptr;
    auto button = CCMenuItemSpriteExtra::create(sprite, target, callback);
    if (!button) return nullptr;
    if (auto disabled = ButtonSprite::create(
            text, 84, 0, .54f, true, "bigFont.fnt", "GJ_button_04.png", 32.f)) {
        button->setDisabledImage(disabled);
    }
    button->setID(id);
    button->setPosition({x, 26.f});
    menu->addChild(button);
    return button;
}

float observedPercent(Observation const& observation) {
    if (observation.complete) return 100.f;
    return std::isfinite(observation.progress) ? std::clamp(observation.progress, 0.f, 100.f) : 0.f;
}

bool searchActive(SearchStatus status) {
    return status == SearchStatus::Running || status == SearchStatus::Validating;
}

#ifdef _WIN32
void pumpWindowMessages() {
    // Keeps the window and the game's input alive during long search
    // bursts: without it Windows would gray the game out as "not
    // responding" while the simulation hogs the main thread.
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}
#else
void pumpWindowMessages() {}
#endif

// Native inline paths inside the hidden resets silence the shared audio
// without passing any hookable entry point. A channel can report playing
// while the whole global group is paused, so check the engine pause state
// too; the menu music channel itself is tracked as the last resort.
bool menuMusicAlive(bool& seen) {
    auto engine = FMODAudioEngine::get();
    if (!engine) return true;
    auto it = engine->m_channelIDToChannel.find(0);
    if (it == engine->m_channelIDToChannel.end() || !it->second) return !seen;
    seen = true;
    bool playing = false;
    if (it->second->isPlaying(&playing) != FMOD_OK) return true;
    return playing;
}

bool simulationMutedAudio(bool& seenChannel) {
    auto engine = FMODAudioEngine::get();
    if (!engine) return false;
    if (engine->m_allAudioPaused || engine->m_globalChannelPaused) return true;
    if (engine->m_globalChannel) {
        bool paused = false;
        if (engine->m_globalChannel->getPaused(&paused) == FMOD_OK && paused) return true;
    }
    return !menuMusicAlive(seenChannel);
}

} // namespace

SolverPopup* SolverPopup::create(GJGameLevel* level) {
    if (!automationAvailable()) return nullptr;
    auto popup = new SolverPopup;
    if (popup->init(level)) {
        popup->autorelease();
        return popup;
    }
    delete popup;
    return nullptr;
}

SolverPopup::~SolverPopup() = default;

bool SolverPopup::init(GJGameLevel* level) {
    if (!level || level->m_levelString.empty() || !Popup::init(PopupWidth, PopupHeight)) return false;
    m_level = level;
    setTitle("Route Pilot");
    setID("route-pilot-solver");

    m_phaseLabel = addLabel(m_mainLayer, "Loading", {Center, 161.f}, .69f, Accent);
    m_detailLabel = addLabel(m_mainLayer, "", {Center, 141.f}, .75f, Muted, "chatFont.fnt");
    m_bestLabel = addLabel(m_mainLayer, "Best: 0.0%", {Center, 117.f}, .53f);
    m_progress = ProgressBar::create(ProgressBar::Style::Solid);
    if (!m_progress) return false;
    m_progress->setPosition({Center, 98.f});
    m_progress->setScaleY(.65f);
    if (auto width = m_progress->getContentSize().width; width > 0.f) {
        m_progress->setScaleX(270.f / width);
    }
    m_progress->setFillColor(Accent);
    m_mainLayer->addChild(m_progress, 1);

    m_exploredLabel = addLabel(m_mainLayer, "Explored: 0", {95.f, 76.f}, .78f, Muted, "chatFont.fnt");
    m_elapsedLabel = addLabel(m_mainLayer, "Elapsed: 0.0 s", {245.f, 76.f}, .78f, Muted, "chatFont.fnt");
    addLabel(m_mainLayer, "A solution is not guaranteed.", {Center, 56.f}, .75f, Muted, "chatFont.fnt");

    auto cancel = addButton(m_buttonMenu, "Cancel", "route-pilot-cancel", "GJ_button_06.png", 68.f,
                            this, menu_selector(SolverPopup::onClose));
    m_retry = addButton(m_buttonMenu, "Retry", "route-pilot-retry", "GJ_button_05.png", Center,
                        this, menu_selector(SolverPopup::onRetry));
    m_play = addButton(m_buttonMenu, "Play", "route-pilot-play", "GJ_button_01.png", 272.f,
                       this, menu_selector(SolverPopup::onPlay));
    if (!cancel || !m_retry || !m_play) return false;

    if (auto sprite = ButtonSprite::create(
            "Self Test", 84, 0, .45f, true, "bigFont.fnt", "GJ_button_04.png", 24.f)) {
        auto button = CCMenuItemSpriteExtra::create(sprite, this, menu_selector(SolverPopup::onSelfTest));
        auto menu = CCMenu::create();
        if (button && menu) {
            button->setPosition({0.f, 0.f});
            menu->setPosition({285.f, 180.f});
            menu->addChild(button);
            m_mainLayer->addChild(menu, 2);
        }
    }
    beginAttempt(true);
    return true;
}

void SolverPopup::beginAttempt(bool tryCache) {
    // A new attempt supersedes the route prepared for explicit autoplay.
    pilot::disarmAutopilot("a new route attempt superseded the prepared route");
    // Keep the shared simulation alive across retries; only the search state
    // resets. Loading starts from update() after the popup has painted.
    if (m_search) {
        m_search->cancel();
        m_search.reset();
    }
    m_cached.reset();
    m_candidate.reset();
    m_verified.reset();
    auto mod = Mod::get();
    m_timeLimit = std::chrono::seconds(std::clamp(mod->getSettingValue<int>("search-seconds"), 10, 3600));
    m_workSlice = std::chrono::milliseconds(std::clamp(mod->getSettingValue<int>("work-ms"), 1, 20));
    m_frontierSize = static_cast<std::size_t>(std::clamp(mod->getSettingValue<int>("frontier-size"), 32, 2048));
    m_cacheRoutes = mod->getSettingValue<bool>("cache-routes");
    m_tryCache = tryCache && m_cacheRoutes;
    m_fingerprint = levelFingerprint(m_level);
    m_stats = {};
    m_recordRetries = 0;
    m_warmupFrames = 3; // Let the window finish painting before long bursts.
    m_started = Clock::now();
    m_deadline = m_started + m_timeLimit;
    setPhase(Phase::Loading, "Loading", "Preparing the hidden simulation.");
    refreshStats();
    scheduleUpdate();
}

void SolverPopup::keepMenuMusic() {
    const auto now = Clock::now();
    if (now - m_lastMusicCheck < 2s) return;
    m_lastMusicCheck = now;
    if (!simulationMutedAudio(m_musicSeen)) return;
    log::info("Route Pilot: the simulation muted the shared audio; restoring it.");
    if (auto engine = FMODAudioEngine::get()) {
        engine->m_allAudioPaused = false;
        engine->m_globalChannelPaused = false;
        if (engine->m_globalChannel) engine->m_globalChannel->setPaused(false);
    }
    if (auto manager = GameManager::get()) manager->fadeInMenuMusic();
}

void SolverPopup::update(float) {
    Ref<SolverPopup> keepAlive(this);
    if (m_updating || m_phase == Phase::Closing) return;
    m_updating = true;
    struct UpdateGuard {
        bool& updating;
        ~UpdateGuard() { updating = false; }
    } guard{m_updating};
    try {
        if (m_session) keepMenuMusic();
        if (m_warmupFrames > 0) {
            // The popup must finish painting at normal FPS before the first
            // long burst takes over the main thread.
            --m_warmupFrames;
            return;
        }
        if (Clock::now() >= m_deadline) {
            if (m_phase == Phase::Loading) {
                finish(Phase::Error, "The simulation did not finish loading in time.");
            } else {
                finish(Phase::Limit, "The time limit expired before a route was verified.");
            }
            return;
        }
        switch (m_phase) {
            case Phase::Loading: pumpLoading(); break;
            case Phase::TestingHold: pumpHold(); break;
            case Phase::ValidatingCache: pumpCachedRoute(); break;
            case Phase::Searching:
            case Phase::ValidatingSearch: pumpSearch(); break;
            case Phase::RecordingRoute: pumpRecording(); break;
            default: return;
        }
        if (m_session) refreshStats();
    } catch (std::exception const& error) {
        log::warn("Route Pilot search failed: {}", error.what());
        finish(Phase::Error, "An unexpected simulation error occurred.");
    } catch (...) {
        finish(Phase::Error, "An unexpected simulation error occurred.");
    }
}

void SolverPopup::pumpLoading() {
    if (!m_session) {
        if (m_tryCache) m_cached = loadRoute(m_level);
        m_session = pilot::acquireSession(m_level);
        if (!m_session) {
            finish(Phase::Error, "Could not create the hidden simulation.");
            return;
        }
        log::info("Route Pilot popup attached to the simulation for \"{}\".",
            m_level->m_levelName);
    }
    m_session->pumpLoading();
    if (!m_session->ready()) {
        if (!m_session->error().empty() || Clock::now() - m_started >= 30s) {
            auto error = m_session->error();
            finish(Phase::Error, error.empty() ? "The simulation did not finish loading in time." : error.c_str());
        }
        return;
    }
    if (!m_cached) {
        startSearch("Trying input sequences in the game simulation.");
        return;
    }

    setPhase(Phase::ValidatingCache, "Validating", "Testing the saved route from the start.");
    if (!m_cursor.reset(*m_session, *m_cached)) {
        finish(Phase::Error, "Could not reset the simulation to validate the saved route.");
    }
}

void SolverPopup::startSearch(char const* detail) {
    m_session->releaseInputs();
    m_session->setSeed(m_seed);
    m_stats = {};
    m_chunkBest = 0.f;
    m_chunkRestarts = 0;
    m_loggedDeathTick = 0;
    m_loggedFrontier = -1.f;
    openProbeLog();

    // Cheap heuristic first: many structures are solved by simply holding the
    // button (the cube auto-jumps on landing), or by driving right in a
    // platformer. It is only a warm-start; the beam search remains available.
    if (!m_session->level()->m_twoPlayerMode) {
        SavedRoute hold;
        hold.seed = m_seed;
        hold.fingerprint = m_fingerprint;
        const auto mask = static_cast<std::uint8_t>(m_session->layer()->m_isPlatformer ? 4 : 1);
        hold.actions = {{mask, 3000}}; // hold jump/right for up to 12.5 s of gameplay
        hold.ticks = 3000;
        m_candidate.emplace(std::move(hold));
        if (m_cursor.reset(*m_session, *m_candidate)) {
            setPhase(Phase::TestingHold, "Searching", "Testing a full-hold input before branching.");
            return;
        }
        m_candidate.reset();
    }
    startBeamSearch(detail);
}

void SolverPopup::startBeamSearch(char const* detail, Route seed) {
    SearchSettings settings;
    settings.prefixReplay = true;
    settings.repairWarmStart = true;
    settings.hillFromRepair = true;
    settings.maxRepairPrefixTicks = 32768;
    settings.repairWindowTicks = static_cast<std::uint32_t>(
        std::clamp(Mod::get()->getSettingValue<int>("repair-window"), 128, 4096));
    settings.maxRepairBacktracks = static_cast<std::size_t>(
        std::clamp(Mod::get()->getSettingValue<int>("repair-backtracks"), 0, 64));
    settings.seedRoute = std::move(seed);
    // Longer holds cover straight-fly segments with fewer snapshot operations.
    settings.actionTicks.push_back(64);
    settings.onRepairProbe = [this](RepairProbe const& probe) { logProbe(probe); };
    auto layer = m_session->layer();
    settings.platformer = layer->m_isPlatformer;
    settings.twoPlayer = m_session->level()->m_twoPlayerMode;
    // Prefix replay never consumes native practice checkpoints.
    settings.maxSnapshots = std::min<std::size_t>(m_frontierSize, 512);
    settings.beamWidth = std::clamp<std::size_t>(
        m_frontierSize / settings.progressBuckets, std::size_t{2}, std::size_t{48});
    settings.maxWallTime = std::chrono::duration_cast<std::chrono::milliseconds>(m_timeLimit);
    // Do not discard a productive repair queue into the non-resumable chunk
    // path at 5M ticks. Wall time, per-route and memory limits still apply.
    settings.maxSimTicks = 50'000'000;
    settings.maxRunTicks = 432'000;
    log::info("Route Pilot starts death-repair search \"{}\" (id {}, seed {}, {}, frontier {}).",
        m_level->m_levelName, m_level->m_levelID, m_seed,
        layer->m_isPlatformer ? "platformer" : "classic", m_frontierSize);
    m_lastImprovement = m_lastStallLog = Clock::now();
    m_heartbeatBest = m_chunkBest;
    m_search = std::make_unique<Search>(*m_session, std::move(settings));
    setPhase(Phase::Searching, "Searching", detail);
}

void SolverPopup::pumpHold() {
    if (!m_candidate) {
        startBeamSearch("Trying input sequences in the game simulation.");
        return;
    }
    auto end = std::min(m_deadline, Clock::now() + m_workSlice);
    auto status = m_cursor.status(m_candidate->actions);
    while (status == ValidationCursor::Status::Running && Clock::now() < end) {
        status = m_cursor.step(*m_session, m_candidate->actions);
        ++m_stats.simulatedTicks;
        m_stats.bestProgress = std::max(m_stats.bestProgress, observedPercent(m_cursor.observation()));
    }
    if (!m_session->error().empty()) {
        finish(Phase::Error, m_session->error().c_str());
        return;
    }
    if (status == ValidationCursor::Status::Complete) {
        auto route = std::move(*m_candidate);
        m_candidate.reset();
        log::info("Route Pilot: solved by holding the button; recording an independent replay.");
        acceptRoute(std::move(route), false);
    } else if (status == ValidationCursor::Status::Mismatch) {
        m_candidate.reset();
        startBeamSearch("Full hold failed. Using death-guided input search.");
    }
}

void SolverPopup::pumpSearch() {
    // Leave room for the renderer between bounded simulation slices.
    const auto burstEnd = Clock::now() + m_workSlice;
    bool longStepWarned = false;
    while (m_search && searchActive(m_search->status()) &&
           Clock::now() < burstEnd && Clock::now() < m_deadline) {
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(m_deadline - Clock::now());
        auto const pumpStart = Clock::now();
        m_search->pump(std::min(m_workSlice, remaining));
        auto const pumpTime = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - pumpStart);
        if (pumpTime > 300ms && !longStepWarned) {
            longStepWarned = true;
            log::warn("Route Pilot: a single simulation step took {} ms (heavy capture/restore) — expect frame drops.",
                pumpTime.count());
        }
        if (pumpTime > 150ms) {
            // A heavy indivisible call: return to the frame now so it keeps
            // ticking between the expensive steps.
            pumpWindowMessages();
            break;
        }
        pumpWindowMessages();
    }
    if (!m_search) return; // cancelled from inside the burst (Cancel button)
    auto status = m_search->status();
    m_stats = m_search->stats();
    // A chunk restart creates a fresh Search with zeroed statistics. Keep the
    // displayed best monotonic even while the new chunk is still catching up.
    m_stats.bestProgress = std::max(m_stats.bestProgress, m_chunkBest);
    const auto now = Clock::now();
    if (m_stats.bestProgress > m_heartbeatBest + .05f) {
        m_heartbeatBest = m_stats.bestProgress;
        m_lastImprovement = now;
    }
    if (now - m_lastImprovement >= 60s && now - m_lastStallLog >= 60s) {
        m_lastStallLog = now;
        log::warn("Route Pilot stall: chunk {}, {}s without improvement; status {}, best {:.2f}%, last death tick {} at ({:.1f}, {:.1f}) mode {}, killer {}; repair active {}, queue {}/192, attempts {}, repair best {}, backtracks {}, explored {}, memory {} KiB.",
            m_chunkRestarts, std::chrono::duration_cast<std::chrono::seconds>(now - m_lastImprovement).count(),
            static_cast<int>(status), m_stats.bestProgress, m_stats.lastDeathTick,
            m_stats.lastDeathX, m_stats.lastDeathY, static_cast<int>(m_stats.lastDeathMode), m_stats.lastKillerId,
            m_stats.repairActive, m_stats.repairQueueSize, m_stats.repairAttempts, m_stats.repairBestTick,
            m_stats.repairBacktracks, m_stats.explored, m_stats.memoryBytes / 1024);
    }
    // One line per 0.1% of progress: what the deepest attempt died on. This is
    // the evidence for fixing a stuck spot without guessing from percentages.
    if (m_stats.lastDeathTick != 0 && m_stats.lastDeathTick != m_loggedDeathTick &&
        m_stats.bestProgress > m_loggedFrontier + 0.1f) {
        m_loggedDeathTick = m_stats.lastDeathTick;
        m_loggedFrontier = m_stats.bestProgress;
        log::info("Route Pilot frontier: {:.2f}% death at tick {} player ({:.1f}, {:.1f}) mode {}{}, killer {} at ({:.1f}, {:.1f}); explored {}, repair attempts {}, repair best tick {}, {} ticks.",
            m_stats.bestProgress, m_stats.lastDeathTick, m_stats.lastDeathX, m_stats.lastDeathY,
            static_cast<int>(m_stats.lastDeathMode), m_stats.lastDeathUpsideDown ? " flipped" : "",
            m_stats.lastKillerId, m_stats.lastKillerX, m_stats.lastKillerY,
            m_stats.explored, m_stats.repairAttempts, m_stats.repairBestTick, m_stats.simulatedTicks);
    }
    if (!m_session->error().empty()) {
        finish(Phase::Error, m_session->error().c_str());
        return;
    }
    switch (status) {
        case SearchStatus::Running:
            // A candidate was rejected during validation and the search
            // returned to exploring: restore the searching labels instead of
            // leaving the popup stuck on "Validating".
            if (m_phase == Phase::ValidatingSearch) {
                setPhase(Phase::Searching, "Searching", "The candidate was rejected. Trying other routes.");
            }
            break;
        case SearchStatus::Validating:
            if (m_phase != Phase::ValidatingSearch) {
                setPhase(Phase::ValidatingSearch, "Validating", "Replaying the candidate from the start.");
            }
            break;
        case SearchStatus::Solved: {
            SavedRoute route;
            route.actions = m_search->solution();
            route.seed = m_session->seed();
            route.fingerprint = m_fingerprint;
            for (auto const& action : route.actions) route.ticks += action.ticks;
            acceptRoute(std::move(route), false);
            break;
        }
        case SearchStatus::Exhausted:
            finish(Phase::Limit, "The search ran out of candidates. Try a different seed.");
            break;
        case SearchStatus::BudgetExceeded: {
            // Chunked solving: a budget stop is not the end if the search made
            // progress. Continue from the best surviving prefix with a fresh
            // local budget instead of restarting the whole level blindly.
            auto seed = m_search->bestRoute();
            const auto best = m_search->stats().bestProgress;
            if (!seed.empty() && best > m_chunkBest + 0.25f &&
                m_chunkRestarts < 12 && Clock::now() < m_deadline) {
                ++m_chunkRestarts;
                m_chunkBest = best;
                log::info("Route Pilot: chunk {} — continuing from the best prefix ({:.1f}%).",
                    m_chunkRestarts, best);
                startBeamSearch("Continuing from the best section found so far.", std::move(seed));
            } else {
                finish(Phase::Limit, "The search reached its time, tick, or memory limit.");
            }
            break;
        }
        case SearchStatus::ValidationFailed:
            finish(Phase::Error, "Normal replay is inconsistent. The route was not accepted.");
            break;
        case SearchStatus::SimulatorError: {
            auto error = m_session->error();
            finish(Phase::Error, error.empty() ? "The game simulation failed." : error.c_str());
            break;
        }
        case SearchStatus::Cancelled:
            finish(Phase::Error, "The search was cancelled.");
            break;
    }
}

void SolverPopup::pumpCachedRoute() {
    auto end = std::min(m_deadline, Clock::now() + m_workSlice);
    auto status = m_cursor.status(m_cached->actions);
    while (status == ValidationCursor::Status::Running && Clock::now() < end) {
        status = m_cursor.step(*m_session, m_cached->actions);
        ++m_stats.simulatedTicks;
        m_stats.bestProgress = std::max(m_stats.bestProgress, observedPercent(m_cursor.observation()));
    }
    if (!m_session->error().empty()) {
        m_cached.reset();
        finish(Phase::Error, m_session->error().c_str());
        return; // the cached route stays on disk: this is not a proven mismatch
    }
    if (status == ValidationCursor::Status::Complete) {
        acceptRoute(std::move(*m_cached), true);
    } else if (status == ValidationCursor::Status::Mismatch) {
        forgetRoute(m_level);
        m_cached.reset();
        startSearch("The saved route failed verification. Searching again.");
    }
}

void SolverPopup::acceptRoute(SavedRoute route, bool fromCache) {
    // Cache validation already produced a path. A fresh candidate starts a
    // separate resumable replay here; completion is finalized by pumpRecording.
    if (!fromCache) {
        m_candidate.emplace(std::move(route));
        setPhase(Phase::RecordingRoute, "Validating", "Recording the route trajectory.");
        if (!m_cursor.reset(*m_session, *m_candidate)) {
            m_candidate.reset();
            finish(Phase::Error, "Could not replay the verified route.");
        }
        return;
    }
    finishRoute(std::move(route), true);
}

void SolverPopup::pumpRecording() {
    if (!m_candidate) {
        finish(Phase::Error, "The route recording state was lost.");
        return;
    }
    auto end = std::min(m_deadline, Clock::now() + m_workSlice);
    auto status = m_cursor.status(m_candidate->actions);
    while (status == ValidationCursor::Status::Running && Clock::now() < end) {
        status = m_cursor.step(*m_session, m_candidate->actions);
        ++m_stats.simulatedTicks;
        m_stats.bestProgress = std::max(m_stats.bestProgress, observedPercent(m_cursor.observation()));
    }
    if (!m_session->error().empty()) {
        finish(Phase::Error, m_session->error().c_str());
        return;
    }
    if (status == ValidationCursor::Status::Complete) {
        auto route = std::move(*m_candidate);
        m_candidate.reset();
        finishRoute(std::move(route), false);
    } else if (status == ValidationCursor::Status::Mismatch) {
        auto seed = m_candidate->actions;
        m_candidate.reset();
        if (m_recordRetries++ < 1) {
            log::warn("Route Pilot: verified route desynced on recording; repairing it locally.");
            startBeamSearch("The verified route desynced. Repairing it around the mismatch.", std::move(seed));
        } else {
            finish(Phase::Error, "The verified route did not replay cleanly.");
        }
    }
}

void SolverPopup::finishRoute(SavedRoute route, bool fromCache) {
    // The path must be attached before readyRoute copies the route into the
    // autopilot's prepared state — the order here mattered once already.
    route.pathX = m_cursor.pathX();
    route.pathY = m_cursor.pathY();
    if (!pilot::readyRoute(m_level, route, m_session->layer())) {
        finish(Phase::Error, "The level page changed. Study the current level again.");
        return;
    }
    m_stats.bestProgress = 100.f;
    m_verified.emplace(std::move(route));
    char const* detail = "Normal route verified. Use Play in this popup.";
    if (!fromCache && m_cacheRoutes && !saveRoute(m_level, *m_verified)) {
        detail = "Route verified. The cache could not be saved.";
    }
    finish(Phase::Solved, detail);
    refreshStats();
}

void SolverPopup::finish(Phase phase, char const* detail) {
    unscheduleUpdate();
    const auto elapsed = std::chrono::duration<double>(Clock::now() - m_started).count();
    log::info("Route Pilot search finished [{}]: best {:.1f}%, explored {}, rejected {}, duplicates {}, prefix failures {}, {} simulated ticks, {:.1f}s.",
        detail, m_stats.bestProgress, m_stats.explored, m_stats.rejectedCandidates,
        m_stats.dedupSkipped, m_stats.prefixFailures, m_stats.simulatedTicks, elapsed);
    char const* title = phase == Phase::Solved ? "Solved" : phase == Phase::Limit ? "Limit reached" : "Error";
    setPhase(phase, title, detail);
    refreshStats();
    stopSearch();
    pilot::restoreMenuAudio();
}

void SolverPopup::setPhase(Phase phase, char const* title, char const* detail) {
    m_phase = phase;
    m_phaseLabel->setString(title);
    m_phaseLabel->setColor(phase == Phase::Solved ? ccColor3B{147, 253, 119}
        : phase == Phase::Error || phase == Phase::Limit ? ccColor3B{255, 185, 120} : Accent);
    m_detailLabel->setString(detail);
    m_detailLabel->limitLabelWidth(PopupWidth - 38.f, .75f, .45f);
    m_retry->setEnabled(phase == Phase::Solved || phase == Phase::Limit || phase == Phase::Error);
    m_play->setEnabled(phase == Phase::Solved && m_verified.has_value());
}

void SolverPopup::refreshStats() {
    auto elapsed = std::chrono::duration<double>(Clock::now() - m_started).count();
    auto verified = m_phase == Phase::Solved;
    m_bestLabel->setString(fmt::format("{}: {:.1f}%",
        verified ? "Verified" : "Explored best", m_stats.bestProgress).c_str());
    m_exploredLabel->setString(fmt::format("Explored: {}", m_stats.explored).c_str());
    m_elapsedLabel->setString(fmt::format("Elapsed: {:.1f} s", elapsed).c_str());
    if (m_progress->getProgress() != m_stats.bestProgress) {
        m_progress->updateProgress(m_stats.bestProgress);
    }
}

void SolverPopup::openProbeLog() {
    // Geode does not create the per-mod save directory on its own: without
    // this every report written there (and the route cache) fails silently.
    std::error_code ec;
    std::filesystem::create_directories(
        std::filesystem::path(Mod::get()->getSaveDir().native()), ec);
    const auto path = std::filesystem::path(Mod::get()->getSaveDir().native()) / "repair-probes.jsonl";
    m_probeLog.open(path, std::ios::binary | std::ios::trunc);
    m_probeLines = 0;
    if (m_probeLog) {
        m_probeLog << "{\"type\":\"metadata\",\"gd\":\"2.2091\",\"geode\":\"6.0.0\","
            "\"format\":\"repair-probes-v1\",\"level\":\"" << m_level->m_levelName << "\"}\n";
    }
}

void SolverPopup::logProbe(RepairProbe const& probe) {
    if (!m_probeLog || m_probeLines >= 6000) return;
    std::ostringstream line;
    line << "{\"type\":\"probe\",\"attempt\":" << probe.attempt
        << ",\"edit\":[" << probe.editTick << ',' << static_cast<int>(probe.editMask) << ',' << probe.editRun << ']'
        << ",\"survived\":" << probe.survivedTick
        << ",\"bestTick\":" << probe.bestTick
        << ",\"best\":" << probe.bestProgress
        << ",\"x\":" << probe.x << ",\"y\":" << probe.y
        << ",\"killer\":" << probe.killerId
        << ",\"kx\":" << probe.killerX << ",\"ky\":" << probe.killerY
        << ",\"mode\":" << static_cast<int>(probe.mode)
        << ",\"flip\":" << (probe.upsideDown ? 1 : 0)
        << ",\"alive\":" << (probe.alive ? 1 : 0)
        << ",\"complete\":" << (probe.complete ? 1 : 0) << "}\n";
    m_probeLog << line.str();
    ++m_probeLines;
    if ((m_probeLines & 31u) == 0) m_probeLog.flush();
}

void SolverPopup::dumpFrontier() {
    if (!m_probeLog.is_open()) return;
    {
        std::ostringstream line;
        line << "{\"type\":\"summary\",\"phase\":" << static_cast<int>(m_phase)
            << ",\"best\":" << m_stats.bestProgress
            << ",\"explored\":" << m_stats.explored
            << ",\"ticks\":" << m_stats.simulatedTicks
            << ",\"backtracks\":" << m_stats.repairBacktracks
            << ",\"deathTick\":" << m_stats.lastDeathTick
            << ",\"x\":" << m_stats.lastDeathX << ",\"y\":" << m_stats.lastDeathY
            << ",\"killer\":" << m_stats.lastKillerId
            << ",\"kx\":" << m_stats.lastKillerX << ",\"ky\":" << m_stats.lastKillerY
            << ",\"mode\":" << static_cast<int>(m_stats.lastDeathMode)
            << ",\"flip\":" << (m_stats.lastDeathUpsideDown ? 1 : 0) << "}\n";
        m_probeLog << line.str();
    }
    // The tail of the best route, one digit per tick, so the approach state
    // (held or released) is known for the fatal spot.
    if (m_search) {
        std::string frames;
        std::uint32_t total = 0;
        for (auto const& action : m_search->bestRoute()) {
            if (action.ticks > 200000) break;
            frames.append(action.ticks, static_cast<char>('0' + action.mask));
            total += action.ticks;
        }
        const auto start = total > 400 ? total - 400 : 0;
        if (start < frames.size()) frames = frames.substr(start);
        m_probeLog << "{\"type\":\"route\",\"total\":" << total
            << ",\"start\":" << start << ",\"frames\":\"" << frames << "\"}\n";
    }
    // Native objects near the deepest death, with the game's own type and
    // hitbox. This is the ground truth that level-string parsing cannot give.
    if (m_session && m_session->layer() && m_session->layer()->m_objects) {
        const auto from = m_stats.lastDeathX - 500.0;
        const auto to = m_stats.lastDeathX + 700.0;
        std::size_t written = 0;
        for (auto object : CCArrayExt<GameObject*>(m_session->layer()->m_objects)) {
            if (written >= 1500) break;
            if (object->m_objectType == GameObjectType::Decoration) continue;
            const auto x = object->getPositionX();
            if (x < from || x > to) continue;
            auto const& rect = object->getObjectRect();
            std::ostringstream line;
            line << "{\"type\":\"object\",\"id\":" << object->m_objectID
                << ",\"t\":" << static_cast<int>(object->m_objectType)
                << ",\"x\":" << x << ",\"y\":" << object->getPositionY()
                << ",\"rx\":" << rect.origin.x << ",\"ry\":" << rect.origin.y
                << ",\"rw\":" << rect.size.width << ",\"rh\":" << rect.size.height << "}\n";
            m_probeLog << line.str();
            ++written;
        }
    }
    m_probeLog.flush();
    m_probeLog.close();
}

void SolverPopup::stopSearch() {
    // Dump while the search and the hidden layer still exist; a later attempt
    // reopens the log from scratch.
    if (m_probeLog.is_open()) {
        if (m_session) dumpFrontier();
        else m_probeLog.close();
    }
    if (m_search) m_search->cancel();
    m_search.reset();
    m_cached.reset();
    m_candidate.reset();
}

void SolverPopup::onRetry(CCObject*) {
    if (m_phase != Phase::Solved && m_phase != Phase::Limit && m_phase != Phase::Error) return;
    m_seed += 0x9e3779b97f4a7c15ull;
    beginAttempt(false);
}

void SolverPopup::onPlay(CCObject* sender) {
    if (m_phase != Phase::Solved || !m_verified || !m_level) return;
    Ref<SolverPopup> keepAlive(this);
    onClose(sender);
    queueInMainThread([] {
        if (!pilot::launchPreparedRoute(nullptr)) {
            FLAlertLayer::create("Route Pilot", "The level page is no longer ready to play.", "OK")->show();
        }
    });
}

void SolverPopup::onSelfTest(CCObject* sender) {
    onClose(sender);
    queueInMainThread([] {
        if (auto popup = SelfTestPopup::create()) {
            popup->show();
        } else {
            FLAlertLayer::create("Route Pilot", "Open a level page before starting Self Test.", "OK")->show();
        }
    });
}

void SolverPopup::onClose(CCObject* sender) {
    if (m_phase == Phase::Closing) return;
    m_phase = Phase::Closing;
    unscheduleUpdate();
    stopSearch();
    pilot::releaseSessionDeferred(std::move(m_session));
    m_verified.reset();
    pilot::restoreMenuAudio();
    Popup::onClose(sender);
}

void SolverPopup::onExit() {
    m_phase = Phase::Closing;
    unscheduleUpdate();
    stopSearch();
    pilot::releaseSessionDeferred(std::move(m_session));
    Popup::onExit();
}

} // namespace pilot
