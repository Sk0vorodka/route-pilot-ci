#include "GameSession.hpp"
#include "replay/RouteStore.hpp"

#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/binding/GameManager.hpp>
#include <Geode/binding/PlayerObject.hpp>
#include <Geode/binding/PlayerCheckpoint.hpp>
#include <Geode/binding/UILayer.hpp>
#include <Geode/binding/SavedActiveObjectState.hpp>
#include <Geode/binding/SavedObjectStateRef.hpp>
#include <Geode/binding/SavedSpecialObjectState.hpp>
#include <Geode/binding/GameObjectPhysics.hpp>
#include <Geode/cocos/CCScheduler.h>
#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <unordered_map>

using namespace geode::prelude;

namespace pilot {
namespace {
    thread_local GameSession* currentSession = nullptr;
    std::unordered_map<GJBaseGameLayer*, GameSession*> sessions;

    // The hidden level flags the view as in gameplay and hides the cursor
    // along paths that are inlined and cannot be hooked. 2.2 obeys the GLFW
    // cursor mode set by CCEGLView::showCursor(bool) (libcocos2d.dll,
    // RVA 0x7BAD0 — absent from bindings, found by the second-opinion
    // disassembly), so drive that API directly at lifecycle points instead
    // of fighting WinAPI per frame.
    void* glViewHandle() {
        return reinterpret_cast<void*>(CCEGLView::sharedOpenGLView());
    }

    bool gameplayActiveFlag() {
        auto view = reinterpret_cast<std::uint8_t*>(glViewHandle());
        // PlayLayer::init / ~PlayLayer read-write this byte directly
        // (G+0x503A7F / G+0x5036D7).
        return view && *(view + 0xED) != 0;
    }

    void setGameplayActive(bool active) {
        auto view = reinterpret_cast<std::uint8_t*>(glViewHandle());
        if (view) *(view + 0xED) = active ? 1 : 0;
    }

    void cocosShowCursor(bool show) {
        auto view = glViewHandle();
        auto base = GetModuleHandleA("libcocos2d.dll");
        if (!view || !base) return;
        auto call = reinterpret_cast<void(__cdecl*)(void*, bool)>(
            reinterpret_cast<std::uintptr_t>(base) + 0x7BAD0);
        call(view, show);
    }

    GJGameLevel* copyLevel(GJGameLevel* source) {
        auto copy = GJGameLevel::create();
        if (!copy) return nullptr;
        copy->copyLevelInfo(source);
        copy->m_levelString = source->m_levelString;
        copy->m_levelName = source->m_levelName;
        copy->m_audioTrack = source->m_audioTrack;
        copy->m_songID = source->m_songID;
        copy->m_twoPlayerMode = source->m_twoPlayerMode;
        copy->m_gameVersion = source->m_gameVersion;
        copy->m_levelLength = source->m_levelLength;
        copy->m_levelVersion = source->m_levelVersion;
        copy->m_lowDetailMode = source->m_lowDetailMode;
        copy->m_lowDetailModeToggled = source->m_lowDetailModeToggled;
        copy->m_disableShake = source->m_disableShake;
        copy->m_disableShakeToggled = source->m_disableShakeToggled;
        copy->m_songIDs = source->m_songIDs;
        copy->m_sfxIDs = source->m_sfxIDs;
        copy->m_platformerSeed = 0;
        copy->m_platformerSave.clear();
        copy->m_platformerSaveReplay.clear();
        copy->m_dontSave = true;
        copy->m_isEditable = false;
        copy->m_isUnlocked = true;
        copy->m_requiredCoins = 0;
        return copy;
    }

    std::uint8_t playerMode(PlayerObject* player) {
        if (player->m_isShip) return 1;
        if (player->m_isBall) return 2;
        if (player->m_isBird) return 3;
        if (player->m_isDart) return 4;
        if (player->m_isRobot) return 5;
        if (player->m_isSpider) return 6;
        if (player->m_isSwing) return 7;
        return 0;
    }

    void mix(std::uint64_t& hash, std::uint64_t value) {
        hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
    }
}

class GameSession::Context {
    GameSession* m_previous;
    PlayLayer* m_previousPlay;
    GJBaseGameLayer* m_previousGame;
    CCScheduler* m_previousScheduler;
    CCActionManager* m_previousActions;
public:
    explicit Context(GameSession& session) {
        auto manager = GameManager::get();
        auto director = CCDirector::get();
        m_previous = currentSession;
        m_previousPlay = manager->m_playLayer;
        m_previousGame = manager->m_gameLayer;
        m_previousScheduler = director->m_pScheduler;
        m_previousActions = director->m_pActionManager;
        currentSession = &session;
        manager->m_playLayer = session.m_layer;
        manager->m_gameLayer = session.m_layer;
        // Borrow these slots only for the scope. Calling the setters would also
        // reschedule the foreground action manager on the wrong scheduler.
        director->m_pScheduler = session.m_scheduler;
        director->m_pActionManager = session.m_actions;
    }
    ~Context() {
        auto manager = GameManager::get();
        auto director = CCDirector::get();
        director->m_pScheduler = m_previousScheduler;
        director->m_pActionManager = m_previousActions;
        manager->m_playLayer = m_previousPlay;
        manager->m_gameLayer = m_previousGame;
        currentSession = m_previous;
    }
};

class GameSession::GameSnapshot final : public Snapshot {
public:
    Ref<CheckpointObject> checkpoint;
    GameSession* owner = nullptr;
    Observation observation;
    std::uint64_t seed = 0;
    std::uint64_t replaySeed = 0;
    std::uint32_t tick = 0;
    int currentStep = 0;
    double extraDelta = 0;
    std::uint8_t held = 0;
    std::map<int, bool> buttons1;
    std::map<int, bool> buttons2;

    std::size_t retainedBytes() const noexcept override {
        if (!checkpoint) return sizeof(*this);
        auto cp = checkpoint.data();
        // The GJGameState copy carries ~30 heap containers (tween actions,
        // per-object position history, event/effect instance vectors,
        // persistent maps, gradient/FSM state) that are not enumerated by
        // name here. Apply a conservative 4x multiplier plus a fixed
        // overhead so the memory budget cannot be fooled by trigger-heavy
        // levels — an undercount was the likely mechanism of the reported
        // "stopped responding" freeze.
        auto const counted =
            sizeof(CheckpointObject) + 2 * sizeof(PlayerCheckpoint)
            + cp->m_vectorSavedObjectStateRef.capacity() * sizeof(SavedObjectStateRef)
            + cp->m_vectorActiveSaveObjectState.capacity() * sizeof(SavedActiveObjectState)
            + cp->m_vectorSpecialSaveObjectState.capacity() * sizeof(SavedSpecialObjectState)
            + cp->m_gameState.m_gameObjectPhysics.size() * (sizeof(GameObjectPhysics) + 64)
            + cp->m_gameState.m_activatedObjectIDs.size() * 64;
        return sizeof(*this) + counted * 4 + 64 * 1024;
    }
};

GameSession::GameSession(GJGameLevel* level) {
    m_level = copyLevel(level);
    m_scheduler = Ref<CCScheduler>::adopt(new CCScheduler);
    m_actions = Ref<CCActionManager>::adopt(new CCActionManager);
    m_scheduler->scheduleUpdateForTarget(m_actions, -1000, false);
}

GameSession::~GameSession() {
    // The hidden layer's init flagged the view as in gameplay and hid the
    // cursor; its own destructor restores both but can be delayed by
    // autorelease/Ref keepers, so hand the view back deterministically.
    // BUT: when this cached session is released because the user launched a
    // real level, that level's own PlayLayer::init has already flipped
    // gameplayActive back on and hidden the cursor — restoring our saved
    // menu state here would freeze its cube and resurrect menu music.
    if (!gameplayActiveFlag()) {
        setGameplayActive(m_savedGameplayActive);
        cocosShowCursor(true);
    }
    if (!m_layer) return;
    Context context(*this);
    releaseInputs();
    m_allowReset = true;
    m_layer->unscheduleAllSelectors();
    if (m_layer->getParent()) m_layer->removeFromParentAndCleanup(true);
    else if (m_entered) {
        m_layer->onExit();
        m_layer->cleanup();
    }
    sessions.erase(m_layer.data());
    m_layer = nullptr;
    m_actions->removeAllActions();
    m_scheduler->unscheduleAll();
}

GameSession* GameSession::active() { return currentSession; }
bool GameSession::automated() { return currentSession != nullptr; }
bool GameSession::silent() { return currentSession && !currentSession->m_presenting; }
bool GameSession::injecting() { return currentSession && currentSession->m_injecting; }
bool GameSession::constructing() { return currentSession && currentSession->m_constructing; }
GameSession* GameSession::owner(GJBaseGameLayer* layer) {
    auto it = sessions.find(layer);
    return it == sessions.end() ? nullptr : it->second;
}

void GameSession::withContext(std::function<void()> const& fn) {
    Context context(*this);
    fn();
}

bool GameSession::begin(CCNode* host) {
    if (!m_level || !host || m_layer) return false;
    m_host = host;
    // PlayLayer::init flips the view's gameplay/cursor state; remember the
    // menu state before that happens so it can be handed back.
    m_savedGameplayActive = gameplayActiveFlag();
    Context context(*this);
    m_constructing = true;
    auto layer = PlayLayer::create(m_level, false);
    m_constructing = false;
    if (!layer) {
        m_error = "The game could not create a simulation of this level.";
        return false;
    }
    m_layer = layer;
    sessions[layer] = this;
    auto manager = GameManager::get();
    manager->m_playLayer = layer;
    manager->m_gameLayer = layer;
    layer->m_isTestMode = true;
    layer->m_isSilent = true;
    layer->m_skipAudioStep = true;
    layer->m_clickBetweenSteps = false;
    layer->m_clickOnSteps = false;
    layer->setVisible(false);
    layer->setID("route-pilot-simulation");
    m_host->addChild(layer, -1000);
    if (!layer->isRunning()) layer->onEnter();
    m_entered = true;
    layer->unscheduleUpdate();
    disableInput();
    // Entering a hidden level can pause the menu music (pauseAllMusic is
    // inlined and cannot be hooked), so bring the menu track back right
    // away. Level music itself is blocked by the audio hooks. The hidden
    // init also flagged the view as in gameplay and hid the cursor: hand
    // both back to the menu page the layer lives on.
    if (auto manager = GameManager::get()) {
        manager->fadeInMenuMusic();
    }
    setGameplayActive(m_savedGameplayActive);
    cocosShowCursor(true);
    return true;
}

void GameSession::onSetup(PlayLayer* layer) {
    if (!m_layer) m_layer = layer;
    sessions[layer] = this;
    m_ready = true;
}

void GameSession::quiesce() {
    if (!m_layer) return;
    // Deliberately outside the audio Context: cocos unschedules from the
    // scheduler that is current right now, and a page re-enter schedules the
    // hidden layer's update on the main scheduler.
    m_layer->unscheduleUpdate();
    disableInput();
}

void GameSession::disableInput() {
    if (!m_layer) return;
    m_layer->setTouchEnabled(false);
    m_layer->setKeyboardEnabled(false);
    m_layer->setKeypadEnabled(false);
    m_layer->setMouseEnabled(false);
    if (m_layer->m_uiLayer) {
        m_layer->m_uiLayer->setVisible(false);
        m_layer->m_uiLayer->setTouchEnabled(false);
        m_layer->m_uiLayer->setKeyboardEnabled(false);
        m_layer->m_uiLayer->setKeypadEnabled(false);
    }
}

void GameSession::pumpLoading() {
    if (!m_layer || m_ready) return;
    Context context(*this);
    // startGame re-schedules the layer's update, so unschedule it before the
    // scheduler ticks: the manual update in step() stays the only one.
    m_layer->unscheduleUpdate();
    m_scheduler->update(TickSeconds);
    disableInput();
}

bool GameSession::ready() const { return m_ready && m_layer && m_layer->m_player1; }

void GameSession::clearTerminal() {
    // Only the search's own terminal flags. The game's death and start state
    // (m_playerDied and friends) belongs to the native reset lifecycle: a
    // delayed native start keeps m_playerDied set until startGameDelayed.
    m_dead = false;
    m_complete = false;
}

bool GameSession::reset() {
    if (!ready()) return false;
    Context context(*this);
    // Practice mode is what makes the checkpoint-based snapshots the search
    // restores from legal. Set before the restart so the native reset sees it.
    m_layer->m_isPracticeMode = true;
    m_layer->m_isTestMode = true;
    m_layer->m_isSilent = !m_presenting;
    m_layer->m_skipAudioStep = !m_presenting;
    m_layer->m_randomSeed = m_seed;
    m_layer->m_recordSeed = m_seed;
    m_layer->m_replayRandSeed = m_seed;
    m_allowReset = true;
    // Native restart: it clears checkpoints, resets the attempt and starts
    // the game (directly or through its own delayed start). An extra
    // startGame() after this re-ran the start sequence on an already started
    // level, tripped the anticheat spike at the spawn and killed every
    // candidate at tick zero.
    m_layer->resetLevelFromStart();
    m_allowReset = false;
    m_layer->unscheduleUpdate();
    m_layer->m_randomSeed = m_seed;
    m_layer->m_recordSeed = m_seed;
    m_layer->m_replayRandSeed = m_seed;
    m_layer->m_extraDelta = 0;
    m_layer->m_resumeTimer = 0;
    m_layer->m_queuedButtons.clear();
    m_layer->m_useReplay = false;
    m_layer->m_recordInputs = false;
    // The native restart can postpone the start behind a short action delay,
    // during which the player is still flagged dead. Step the scheduler until
    // the start fires so the search never observes that pre-start window.
    for (int pump = 0; pump < 120 && m_layer->m_playerDied; ++pump) {
        m_scheduler->update(TickSeconds);
    }
    if (m_layer->m_playerDied) {
        log::warn("Route Pilot sim restart did not finish starting within the pump budget.");
    }
    clearTerminal();
    m_held = 0;
    m_tick = 0;
    m_deathLogs = 0;
    applyMask(0, true);
    disableInput();
    auto spawn = observe();
    log::info("Route Pilot sim spawn: ({:.1f}, {:.1f}) mode {}, progress {:.1f}%.",
        spawn.x, spawn.y, spawn.mode, spawn.progress);
    return true;
}

void GameSession::applyMask(std::uint8_t mask, bool force) {
    if (!m_layer) return;
    m_injecting = true;
    for (unsigned i = 0; i < 6; ++i) {
        bool down = (mask & (1u << i)) != 0;
        if (force || down != ((m_held & (1u << i)) != 0)) {
            m_layer->handleButton(down, static_cast<int>(i % 3) + 1, i < 3);
        }
    }
    m_injecting = false;
    m_held = mask;
}

void GameSession::releaseInputs() {
    if (!m_layer || !m_layer->m_player1) return;
    Context context(*this);
    applyMask(0, true);
    m_layer->m_queuedButtons.clear();
}

Observation GameSession::observe() const {
    Observation result;
    if (!m_layer || !m_layer->m_player1) { result.alive = false; return result; }
    auto layer = m_layer.data();
    auto p = layer->m_player1;
    result.alive = !m_dead && !p->m_isDead;
    result.complete = m_complete;
    result.progress = m_complete ? 100.f : std::clamp(layer->getCurrentPercent(), 0.f, 99.9f);
    result.x = p->getPositionX();
    result.y = p->getPositionY();
    result.vx = p->m_platformerXVelocity;
    result.vy = p->m_yVelocity;
    result.mode = playerMode(p);
    result.grounded = p->m_isOnGround;
    result.dual = layer->m_gameState.m_isDualMode;
    if (result.dual && layer->m_player2) {
        auto p2 = layer->m_player2;
        result.alive = result.alive && !p2->m_isDead;
        result.x2 = p2->getPositionX();
        result.y2 = p2->getPositionY();
        result.vx2 = p2->m_platformerXVelocity;
        result.vy2 = p2->m_yVelocity;
    }
    std::uint64_t key = layer->m_randomSeed;
    mix(key, m_tick);
    mix(key, static_cast<std::uint64_t>(std::llround(result.y * 16)));
    mix(key, static_cast<std::uint64_t>(std::llround(result.vy * 64)));
    mix(key, result.mode | (p->m_isUpsideDown << 4) | (m_held << 8));
    mix(key, layer->m_gameState.m_currentProgress);
    result.stateKey = key;
    result.heldMask = m_held;
    return result;
}

Observation GameSession::step(std::uint8_t mask) {
    if (!ready() || m_dead || m_complete) return observe();
    Context context(*this);
    applyMask(mask);
    // Unschedule before the scheduler ticks: startGame re-schedules the
    // layer's update, and letting the scheduler run it plus the manual call
    // below would advance physics twice in one simulation tick.
    m_layer->unscheduleUpdate();
    m_scheduler->update(TickSeconds);
    m_layer->update(TickSeconds);
    ++m_tick;
    return observe();
}

std::shared_ptr<Snapshot> GameSession::capture() {
    if (!ready() || m_dead || m_complete) return {};
    Context context(*this);
    auto cp = m_layer->createCheckpoint();
    if (!cp) return {};
    auto snapshot = std::make_shared<GameSnapshot>();
    snapshot->checkpoint = cp;
    snapshot->owner = this;
    snapshot->tick = m_tick;
    snapshot->held = m_held;
    snapshot->seed = m_layer->m_randomSeed;
    snapshot->replaySeed = m_layer->m_replayRandSeed;
    snapshot->extraDelta = m_layer->m_extraDelta;
    snapshot->currentStep = m_layer->m_currentStep;
    snapshot->buttons1 = m_layer->m_player1->m_holdingButtons;
    if (m_layer->m_player2) snapshot->buttons2 = m_layer->m_player2->m_holdingButtons;
    snapshot->observation = observe();
    return snapshot;
}

bool GameSession::restore(std::shared_ptr<Snapshot> const& base) {
    auto snapshot = std::dynamic_pointer_cast<GameSnapshot>(base);
    if (!ready() || !snapshot || snapshot->owner != this || !snapshot->checkpoint) return false;
    Context context(*this);
    m_allowReset = true;
    m_layer->removeAllCheckpoints();
    m_layer->m_isPracticeMode = true;
    m_layer->storeCheckpoint(snapshot->checkpoint);
    m_layer->resetLevel();
    m_allowReset = false;
    clearTerminal();
    m_layer->m_isTestMode = true;
    m_layer->m_isSilent = !m_presenting;
    m_layer->m_skipAudioStep = !m_presenting;
    m_layer->m_randomSeed = snapshot->seed;
    m_layer->m_replayRandSeed = snapshot->replaySeed;
    m_layer->m_extraDelta = snapshot->extraDelta;
    m_layer->m_currentStep = snapshot->currentStep;
    m_layer->m_resumeTimer = 0;
    m_layer->m_queuedButtons.clear();
    m_layer->m_player1->m_holdingButtons = snapshot->buttons1;
    if (m_layer->m_player2) m_layer->m_player2->m_holdingButtons = snapshot->buttons2;
    m_held = snapshot->held;
    m_tick = snapshot->tick;
    m_layer->unscheduleUpdate();
    disableInput();
    auto now = observe();
    if (std::abs(now.x - snapshot->observation.x) > .05 ||
        std::abs(now.y - snapshot->observation.y) > .05) {
        m_error = "This level cannot restore simulation checkpoints reliably.";
        return false;
    }
    return true;
}

void GameSession::onDeath(PlayerObject* player, GameObject* object) {
    // Log the first deaths of a session with enough detail to diagnose
    // instant deaths at the spawn without running the game locally.
    if (m_deathLogs < 3) {
        ++m_deathLogs;
        auto const anticheat = object && m_layer && object == m_layer->m_anticheatSpike;
        if (object) {
            log::info("Route Pilot sim death #{} at tick {}: object {}{} at ({:.1f}, {:.1f}); player ({:.1f}, {:.1f}) mode {}.",
                m_deathLogs, m_tick, object->m_objectID, anticheat ? " (anticheat)" : "",
                object->getPositionX(), object->getPositionY(),
                player ? player->getPositionX() : 0.f, player ? player->getPositionY() : 0.f,
                player ? playerMode(player) : 255u);
        } else {
            log::info("Route Pilot sim death #{} at tick {}: no kill object; player ({:.1f}, {:.1f}).",
                m_deathLogs, m_tick,
                player ? player->getPositionX() : 0.f, player ? player->getPositionY() : 0.f);
        }
    }
    m_dead = true;
    m_layer->m_playerDied = true;
    if (player) player->m_isDead = true;
}

void GameSession::onComplete() {
    m_complete = true;
    if (m_layer) m_layer->m_hasCompletedLevel = true;
}

void GameSession::setPresentation(bool visible) {
    m_presenting = visible;
    if (!m_layer) return;
    Context context(*this);
    m_layer->setVisible(visible);
    m_layer->setZOrder(0);
    m_layer->m_isSilent = !visible;
    m_layer->m_skipAudioStep = !visible;
    if (visible) m_layer->updateTestModeLabel();
}

// Session reuse across popup opens and retries. Creating and destroying a
// hidden PlayLayer inside a button click is what causes the freeze, so the
// LevelInfoLayer hooks own the whole lifecycle instead.
namespace {
    std::shared_ptr<GameSession> s_session;
    std::string s_sessionFingerprint;
    // The level page registers itself on enter and clears this on exit, so
    // the pointer never outlives the page.
    CCNode* s_pageHost = nullptr;
}

void pilot::setSessionHost(CCNode* host) { s_pageHost = host; }

std::shared_ptr<GameSession> pilot::acquireSession(GJGameLevel* level) {
    if (!level) return nullptr;
    if (s_session && s_sessionFingerprint == levelFingerprint(level) &&
        s_session->level() && s_session->layer()) {
        return s_session;
    }
    releaseSession();
    if (!s_pageHost) {
        log::warn("Route Pilot has no level page to host the simulation.");
        return nullptr;
    }
    auto session = std::make_shared<GameSession>(level);
    if (!session->begin(s_pageHost)) {
        log::warn("Route Pilot could not start the simulation: {}", session->error());
        return nullptr;
    }
    s_sessionFingerprint = levelFingerprint(level);
    s_session = std::move(session);
    log::info("Route Pilot simulation ready for fingerprint {}.", s_sessionFingerprint);
    return s_session;
}

void pilot::releaseSession() {
    s_session.reset();
    s_sessionFingerprint.clear();
}

void pilot::restoreMenuAudio() {
    // When a real level is taking over (its PlayLayer::init flipped
    // gameplayActive back on before this cached session was released), the
    // level owns audio and the view: starting menu music here would play it
    // over gameplay, and forcing the cursor visible would fight the level.
    if (gameplayActiveFlag()) return;
    cocosShowCursor(true);
    if (auto manager = GameManager::get()) {
        manager->fadeInMenuMusic();
    }
}

} // namespace pilot
