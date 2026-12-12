#include "GameSession.hpp"
#include "replay/RouteStore.hpp"
#include "game/Autopilot.hpp"
#include "game/Compatibility.hpp"

#include <Geode/binding/CheckpointObject.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/Enums.hpp>
#include <Geode/binding/GameManager.hpp>
#include <Geode/binding/GameObjectPhysics.hpp>
#include <Geode/binding/PlayerCheckpoint.hpp>
#include <Geode/binding/PlayerObject.hpp>
#include <Geode/binding/SavedActiveObjectState.hpp>
#include <Geode/binding/SavedObjectStateRef.hpp>
#include <Geode/binding/SavedSpecialObjectState.hpp>
#include <Geode/binding/UILayer.hpp>
#include <Geode/cocos/CCScheduler.h>
#include <Geode/cocos/cocoa/CCAutoreleasePool.h>
#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <string>
#include <sstream>
#include <unordered_map>

using namespace geode::prelude;

namespace pilot {
namespace {
    thread_local GameSession* currentSession = nullptr;
    bool shuttingDown = false;
    auto& sessions = *new std::unordered_map<GJBaseGameLayer*, GameSession*>;

#ifdef _WIN32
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
#else
    // Android has no mouse cursor and no libcocos2d.dll RVA: the view/cursor
    // helpers become no-ops; the rest of the mod uses Geode bindings.
    void* glViewHandle() { return nullptr; }
    bool gameplayActiveFlag() { return false; }
    void setGameplayActive(bool) {}
    void cocosShowCursor(bool) {}
#endif

    bool foregroundGameplayActive(PlayLayer* closedLayer) {
        if (gameplayActiveFlag()) return true;
        auto manager = GameManager::get();
        auto layer = manager ? manager->m_playLayer : nullptr;
        // After a hidden close GameManager can still contain the closed raw
        // pointer. Compare its identity without dereferencing it; a different
        // non-hidden layer means native gameplay owns the audio now.
        return layer && layer != closedLayer && !GameSession::owner(layer);
    }

    class LocalPool {
    public:
        LocalPool() { CCPoolManager::sharedPoolManager()->push(); }
        ~LocalPool() { CCPoolManager::sharedPoolManager()->pop(); }
    };

    void bindNode(CCNode* node, CCScheduler* scheduler, CCActionManager* actions) {
        if (!node) return;
        if (node->getScheduler() != scheduler) node->setScheduler(scheduler);
        if (node->getActionManager() != actions) node->setActionManager(actions);
        if (auto children = node->getChildren()) {
            for (auto child : CCArrayExt<CCNode*>(children)) {
                bindNode(child, scheduler, actions);
            }
        }
    }

    void disableNodeInput(CCNode* node) {
        if (!node) return;
        if (auto layer = typeinfo_cast<CCLayer*>(node)) {
            layer->setTouchEnabled(false);
            layer->setKeyboardEnabled(false);
            layer->setKeypadEnabled(false);
            layer->setMouseEnabled(false);
        }
        if (auto children = node->getChildren()) {
            for (auto child : CCArrayExt<CCNode*>(children)) disableNodeInput(child);
        }
    }

    GJGameLevel* copyLevel(GJGameLevel* source) {
        auto copy = GJGameLevel::create();
        if (!copy) return nullptr;
        copy->copyLevelInfo(source);
        copy->m_levelID = 0;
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
    Ref<GameManager> m_manager;
    Ref<CCDirector> m_director;
    Ref<PlayLayer> m_previousPlay;
    Ref<GJBaseGameLayer> m_previousGame;
    Ref<CCScheduler> m_previousScheduler;
    Ref<CCActionManager> m_previousActions;
public:
    explicit Context(GameSession& session) {
        m_manager = GameManager::get();
        m_director = CCDirector::get();
        auto manager = m_manager.data();
        auto director = m_director.data();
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
        auto manager = m_manager.data();
        auto director = m_director.data();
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
        // GJGameState owns many more heap containers than the bindings expose
        // individually. Keep the conservative estimate used by the original
        // snapshot implementation so trigger-heavy levels stay within budget.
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

void GameSession::prepareEffectObjects() {
    // Read native objects after the layer is set up: the raw level string can
    // be compressed or absent in the constructor, but the objects already exist.
    m_effectObjects.clear();
    if (!m_layer || !m_layer->m_objects) return;
    for (auto object : CCArrayExt<GameObject*>(m_layer->m_objects)) {
        const int id = object->m_objectID;
        if (id != 35 && id != 36 && id != 67 && id != 84 && id != 140 &&
            id != 141 && id != 1022 && id != 1330 && id != 1333) continue;
        m_effectObjects.push_back({id, object->getPositionX(), object->getPositionY()});
    }
    std::sort(m_effectObjects.begin(), m_effectObjects.end(), [](auto const& a, auto const& b) {
        return a.x < b.x;
    });
}

void GameSession::updateEffectProximity(Observation& result) const {
    if (!m_layer || !m_layer->m_player1) return;
    auto player = m_layer->m_player1;
    const auto x = player->getPositionX();
    const auto y = player->getPositionY();
    for (auto const& object : m_effectObjects) {
        if (object.x < x - 30.f) continue;
        if (object.x > x + 180.f) break;
        if (std::abs(object.y - y) > 150.f) continue;
        if (object.id == 35 || object.id == 67 || object.id == 140) {
            result.padNear = true;
        } else {
            result.ringNear = true;
        }
    }
}

void GameSession::scanHazardsAhead() {
    if (!m_layer || !m_layer->m_player1 || !m_layer->m_objects) return;
    const auto px = m_layer->m_player1->getPositionX();
    if (px - m_hazardScanX < 150.f) return;
    m_hazardScanX = px;
    bool added = false;
    for (auto object : CCArrayExt<GameObject*>(m_layer->m_objects)) {
        // Flying-mode corridor safety needs walls too, not just lethal objects:
        // a narrow passage between solids is invisible to a hazard-only scan.
        if (object->m_objectType != GameObjectType::Hazard &&
            object->m_objectType != GameObjectType::Solid &&
            object->m_objectType != GameObjectType::Slope) continue;
        const auto ox = object->getPositionX();
        if (ox < px - 150.f || ox > px + 1200.f) continue;
        auto const& rect = object->getObjectRect();
        // The level keeps its objects across native resets, so id + quantized
        // position is a stable dedup key for the whole search.
        const auto qx = static_cast<std::uint64_t>(std::llround(rect.origin.x * 2));
        const auto qy = static_cast<std::uint64_t>(std::llround(rect.origin.y * 2));
        std::uint64_t key = static_cast<std::uint32_t>(object->m_objectID);
        key = (key * 1000003u) ^ qx;
        key = (key * 1000003u) ^ qy;
        if (!m_hazardKeys.insert(key).second) continue;
        m_hazards.push_back({object->m_objectID, rect.origin.x, rect.origin.y,
            rect.size.width, rect.size.height});
        added = true;
    }
    if (added) {
        std::sort(m_hazards.begin(), m_hazards.end(), [](auto const& a, auto const& b) {
            return a.x < b.x;
        });
    }
}

float GameSession::hazardDistance(float x, float y) const {
    float best = 1000.f;
    m_lastHazardY = y;
    for (auto const& hazard : m_hazards) {
        if (hazard.x + hazard.w < x - 60.f) continue;
        if (hazard.x > x + 400.f) break;
        const float dx = std::max({hazard.x - x, 0.f, x - (hazard.x + hazard.w)});
        const float dy = std::max({hazard.y - y, 0.f, y - (hazard.y + hazard.h)});
        const auto dist = std::sqrt(dx * dx + dy * dy);
        if (dist < best) {
            best = dist;
            m_lastHazardY = hazard.y + hazard.h * 0.5f;
        }
        if (best <= 0.f) break;
    }
    return best;
}

GameSession::~GameSession() { close(); }

void GameSession::close() {
    if (m_closed) return;
    m_closed = true;
    m_ready = false;
    if (!m_layer && !m_host) {
        m_hookSuspension.reset();
        m_scheduler = nullptr;
        m_actions = nullptr;
        m_level = nullptr;
        return;
    }
    auto manager = GameManager::get();
    const bool savedViewActive = gameplayActiveFlag();
    const bool foregroundPlaying = manager && manager->m_playLayer &&
        manager->m_playLayer != m_layer.data() && !owner(manager->m_playLayer);
    {
        Context context(*this);
        LocalPool pool;
        releaseInputs();
        m_allowReset = true;
        if (m_layer) m_layer->unscheduleAllSelectors();
        m_scheduler->unscheduleAll();
        m_actions->removeAllActions();
        if (m_layer) {
            // Native scene transitions normally clear the previous level's
            // objects outside onExit/destruction. A hidden PlayLayer has no
            // such transition, so perform that cleanup explicitly before the
            // next session is created.
            const auto before = m_layer->m_objects ? m_layer->m_objects->count() : 0;
            m_layer->removeAllObjects();
            const auto after = m_layer->m_objects ? m_layer->m_objects->count() : 0;
            log::info("Route Pilot simulation cleanup: objects {} -> {}.", before, after);
        }
        if (m_host) {
            if (m_host->getParent()) m_host->removeFromParentAndCleanup(false);
            if (m_entered && m_host->isRunning()) m_host->onExit();
            m_host->removeAllChildrenWithCleanup(true);
            m_host->cleanup();
        }
        if (m_layer) sessions.erase(m_layer.data());
        m_layer = nullptr;
        m_host = nullptr;
        m_entered = false;
    }
    // The hidden level is gone, so other mods may run again.
    m_hookSuspension.reset();
    m_scheduler = nullptr;
    m_actions = nullptr;
    m_level = nullptr;
    if (foregroundPlaying) {
        setGameplayActive(savedViewActive);
    } else {
        setGameplayActive(m_savedGameplayActive);
        cocosShowCursor(true);
    }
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

bool GameSession::begin() {
    if (!automationAvailable()) {
        m_error = GlobedUnavailableMessage;
        return false;
    }
    if (!m_level || m_closed || m_layer) return false;
    // Other mods' hooks expect the real level; keep them out of the hidden one
    // from before it is created until it is torn down.
    m_hookSuspension.emplace();
    m_savedGameplayActive = gameplayActiveFlag();
    Context context(*this);
    LocalPool pool;
    m_host = CCNode::create();
    if (!m_host) return false;
    bindNode(m_host, m_scheduler, m_actions);
    m_constructing = true;
    auto layer = PlayLayer::create(m_level, false);
    m_constructing = false;
    if (!layer) {
        m_error = "The game could not create a simulation of this level.";
        return false;
    }
    m_layer = layer;
    sessions[layer] = this;
    log::info("Route Pilot simulation content: id {}, version {}, objects {}, native-created {}.",
        m_level->m_levelID, m_level->m_levelVersion,
        layer->m_objects ? layer->m_objects->count() : 0, layer->m_objectsCreated);
    auto manager = GameManager::get();
    manager->m_playLayer = layer;
    manager->m_gameLayer = layer;
    layer->m_isTestMode = false;
    layer->m_isPracticeMode = false;
    layer->m_isSilent = true;
    layer->m_skipAudioStep = true;
    // Input-step settings (CBF/COS) are read from the game variables by the
    // native init that just ran — the same code path the real play uses, so
    // they already agree and must not be overridden here.
    layer->setVisible(false);
    layer->setID("route-pilot-simulation");
    bindNode(layer, m_scheduler, m_actions);
    m_host->addChild(layer, -1000);
    m_host->onEnter();
    m_entered = true;
    layer->unscheduleUpdate();
    disableNodeInput(m_host);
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
    if (m_closed || (m_layer && m_layer.data() != layer)) return;
    if (!m_layer) m_layer = layer;
    sessions[layer] = this;
    m_ready = true;
    m_levelEndX = 0.f;
    if (m_layer->m_objects) {
        for (auto object : CCArrayExt<GameObject*>(m_layer->m_objects)) {
            m_levelEndX = std::max(m_levelEndX, object->getPositionX());
        }
    }
    m_levelEndX += 340.f;
    prepareEffectObjects();
}

void GameSession::quiesce() {
    if (!m_layer) return;
    // This layer never participates in the page's onEnter/onExit cascade.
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
    if (!m_layer || m_closed || ready()) return;
    Context context(*this);
    LocalPool pool;
    // startGame re-schedules the layer's update, so unschedule it before the
    // scheduler ticks: the manual update in step() stays the only one.
    m_layer->unscheduleUpdate();
    m_scheduler->update(TickSeconds);
    disableNodeInput(m_host);
    disableInput();
}

bool GameSession::ready() const {
    return !shuttingDown && !m_closed && m_ready && m_layer &&
        m_layer->m_player1 && m_layer->m_started;
}

void GameSession::clearTerminal() {
    // Only the search's own terminal flags. The game's death and start state
    // (m_playerDied and friends) belongs to the native reset lifecycle: a
    // delayed native start keeps m_playerDied set until startGameDelayed.
    m_dead = false;
    m_complete = false;
}

bool GameSession::reset() {
    if (!ready()) return false;
    m_error.clear();
    Context context(*this);
    LocalPool pool;
    // Branches are reconstructed from normal-mode prefixes, not practice
    // checkpoints. Native collision and input behavior stays unchanged.
    m_layer->m_isPracticeMode = false;
    m_layer->m_isTestMode = false;
    m_layer->m_isSilent = !m_presenting;
    m_layer->m_skipAudioStep = !m_presenting;
    releaseInputs();
    m_allowReset = true;
    struct ResetGuard {
        bool& allowed;
        ~ResetGuard() { allowed = false; }
    } guard{m_allowReset};
    if (!withNativeResetSeed(m_layer, m_seed, [this] { m_layer->resetLevelFromStart(); })) {
        m_error = "The native reset did not reproduce the requested seed.";
        return false;
    }
    m_layer->unscheduleUpdate();
    m_layer->m_extraDelta = 0;
    m_layer->m_resumeTimer = 0;
    m_layer->m_queuedButtons.clear();
    m_layer->m_useReplay = false;
    m_layer->m_recordInputs = false;
    // Loading completion and playerDied alone do not establish startup.
    for (int pump = 0; pump < 120 &&
         (!m_layer->m_started || m_layer->m_playerDied); ++pump) {
        m_layer->unscheduleUpdate();
        m_scheduler->update(TickSeconds);
        disableNodeInput(m_host);
    }
    if (!m_layer->m_started || m_layer->m_playerDied) {
        m_error = "The normal-mode simulation did not finish starting.";
        return false;
    }
    m_layer->unscheduleUpdate();
    clearTerminal();
    m_held = 0;
    m_tick = 0;
    disableNodeInput(m_host);
    disableInput();
    m_hazards.clear();
    m_hazardKeys.clear();
    m_hazardScanX = -1e9f;
    scanHazardsAhead();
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
    result.x = p->getPositionX();
    result.y = p->getPositionY();
    result.progress = m_complete ? 100.f : std::clamp(layer->getCurrentPercent(), 0.f, 99.9f);
    if (!m_complete && layer->m_isPlatformer) {
        // Platformer has no native percent bar; drive the search by distance.
        // m_levelLength can be zero in the hidden layer, so keep a native
        // max-object-x fallback instead of reporting 0% forever.
        const auto length = std::max(layer->m_levelLength, m_levelEndX);
        if (length > 1.f) {
            result.progress = std::clamp(static_cast<float>(result.x) / length * 100.f, 0.f, 99.9f);
        }
    }
    result.vx = p->m_platformerXVelocity;
    result.vy = p->m_yVelocity;
    result.mode = playerMode(p);
    result.grounded = p->m_isOnGround;
    result.dual = layer->m_gameState.m_isDualMode;
    result.ringNear = p->m_touchedRing;
    result.padNear = p->m_touchedPad;
    result.ringTouch = p->m_touchedRing;
    result.padTouch = p->m_touchedPad;
    updateEffectProximity(result);
    // Exact effect positions let repair place a flip N units before the pad,
    // converted to ticks by the measured horizontal speed.
    for (auto const& effect : m_effectObjects) {
        if (effect.x < result.x - 30.f || effect.x > result.x + 300.f) continue;
        if (effect.id == 35 || effect.id == 67 || effect.id == 140) {
            if (result.nextPadX < 0.f) { result.nextPadX = effect.x; result.nextPadY = effect.y; }
        } else if (result.nextOrbX < 0.f) {
            result.nextOrbX = effect.x; result.nextOrbY = effect.y;
        }
    }
    result.hazardDist = hazardDistance(static_cast<float>(result.x), static_cast<float>(result.y));
    result.hazardY = m_lastHazardY;
    if (!result.alive && m_lastDeath.valid && m_lastDeath.tick == m_tick) {
        result.deathTick = m_lastDeath.tick;
        result.killerId = m_lastDeath.objectId;
        result.killerX = m_lastDeath.objectX;
        result.killerY = m_lastDeath.objectY;
    }
    result.upsideDown = p->m_isUpsideDown;
    if (result.dual && layer->m_player2) {
        auto p2 = layer->m_player2;
        result.alive = result.alive && !p2->m_isDead;
        result.x2 = p2->getPositionX();
        result.y2 = p2->getPositionY();
        result.vx2 = p2->m_platformerXVelocity;
        result.vy2 = p2->m_yVelocity;
        result.ringNear = result.ringNear || p2->m_touchedRing;
        result.padNear = result.padNear || p2->m_touchedPad;
        result.ringTouch = result.ringTouch || p2->m_touchedRing;
        result.padTouch = result.padTouch || p2->m_touchedPad;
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
    scanHazardsAhead();
    m_pendingMask = mask;
    m_stepCalls = 0;
    m_stepping = true;
    struct StepGuard {
        bool& stepping;
        ~StepGuard() { stepping = false; }
    } guard{m_stepping};
    const auto extraBefore = m_layer->m_extraDelta;
    const auto resumeBefore = m_layer->m_resumeTimer;
    // Native startup/resume updates can advance no physics. They must not
    // consume an action: one engine update is one logical tick, however many
    // substeps (full or Click-Between-Steps halves) it contains.
    for (unsigned pump = 0; pump < 8 && !m_stepCalls && !m_dead && !m_complete; ++pump) {
        m_layer->unscheduleUpdate();
        m_scheduler->update(TickSeconds);
        m_layer->unscheduleUpdate();
        m_layer->update(TickSeconds);
    }
    if (!m_stepCalls) {
        log::warn("Simulation tick mismatch: mask {}, calls {}, extra {} -> {}, resume {} -> {}, started {}, playerDied {}.",
            static_cast<int>(mask), m_stepCalls,
            extraBefore, m_layer->m_extraDelta, resumeBefore, m_layer->m_resumeTimer,
            m_layer->m_started, m_layer->m_playerDied);
        m_error = "The simulation did not advance exactly one physics tick.";
        m_dead = true;
        if (++m_simFailures >= 8) m_fatal = m_error;
    } else {
        ++m_tick;
        m_simFailures = 0;
    }
    return observe();
}

void GameSession::beforePhysicsTick(float dt, bool half, bool last) {
    if (!m_stepping) return;
    if (!isCompatiblePhysicsTick(dt, half, last)) {
        m_error = "This level changes the validated 240-Hz physics step.";
        m_fatal = m_error;
        m_dead = true;
        return;
    }
    // The input for this logical tick applies at its first substep, matching
    // a real click that lands just before the native update.
    if (!m_stepCalls) applyMask(m_pendingMask);
    ++m_stepCalls;
    if (m_tickLogs++ < 6) {
        log::info("Simulation boundary: tick {}, dt {}, half {}, last {}, started {}, resume {}.",
            m_tick, dt, half, last, m_layer->m_started, m_layer->m_resumeTimer);
    }
}

std::shared_ptr<Snapshot> GameSession::capture() {
    if (!ready() || m_dead || m_complete) return {};
    Context context(*this);
    LocalPool pool;
    auto cp = m_layer->createCheckpoint();
    if (!cp) return {};
    auto snapshot = std::make_shared<GameSnapshot>();
    snapshot->checkpoint = cp;
    snapshot->owner = this;
    snapshot->observation = observe();
    snapshot->tick = m_tick;
    snapshot->held = m_held;
    snapshot->seed = m_layer->m_randomSeed;
    snapshot->replaySeed = m_layer->m_replayRandSeed;
    snapshot->extraDelta = m_layer->m_extraDelta;
    snapshot->currentStep = m_layer->m_currentStep;
    snapshot->buttons1 = m_layer->m_player1->m_holdingButtons;
    if (m_layer->m_player2) snapshot->buttons2 = m_layer->m_player2->m_holdingButtons;
    return snapshot;
}

bool GameSession::restore(std::shared_ptr<Snapshot> const& base) {
    auto snapshot = std::dynamic_pointer_cast<GameSnapshot>(base);
    if (!ready() || !snapshot || snapshot->owner != this || !snapshot->checkpoint) return false;
    m_error.clear();
    Context context(*this);
    LocalPool pool;
    m_layer->m_isSilent = !m_presenting;
    m_layer->m_skipAudioStep = !m_presenting;
    releaseInputs();
    m_layer->removeAllCheckpoints();
    // Practice mode is scoped to the native checkpoint load and delayed start.
    // Simulation always resumes with the same normal-mode flags as reset().
    m_layer->m_isPracticeMode = true;
    m_layer->m_isTestMode = true;
    m_layer->storeCheckpoint(snapshot->checkpoint);
    m_allowReset = true;
    struct ResetGuard {
        bool& allowed;
        ~ResetGuard() { allowed = false; }
    } guard{m_allowReset};
    const bool seeded = withNativeResetSeed(m_layer, snapshot->seed, [this] {
        m_layer->resetLevel();
    });
    m_layer->unscheduleUpdate();
    m_layer->m_useReplay = false;
    m_layer->m_recordInputs = false;
    m_layer->m_queuedButtons.clear();
    if (!seeded) {
        m_layer->m_isPracticeMode = false;
        m_layer->m_isTestMode = false;
        m_error = "The native checkpoint reset did not reproduce the captured seed.";
        return false;
    }
    m_layer->m_randomSeed = snapshot->seed;
    m_layer->m_replayRandSeed = snapshot->replaySeed;
    m_layer->m_extraDelta = snapshot->extraDelta;
    m_layer->m_currentStep = snapshot->currentStep;
    m_layer->m_resumeTimer = 0;
    // Match the full-reset lifecycle: native loading can defer startGame, and
    // those startup updates must not be mistaken for simulation steps.
    for (int pump = 0; pump < 120 &&
         (!m_layer->m_started || m_layer->m_playerDied); ++pump) {
        m_layer->unscheduleUpdate();
        m_scheduler->update(TickSeconds);
        disableNodeInput(m_host);
    }
    m_layer->m_isPracticeMode = false;
    m_layer->m_isTestMode = false;
    if (!m_layer->m_started || m_layer->m_playerDied) {
        m_error = "The checkpoint simulation did not finish starting in normal mode.";
        return false;
    }
    m_layer->unscheduleUpdate();
    clearTerminal();
    // Reassert clock and RNG state after any delayed native start callbacks.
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
    disableNodeInput(m_host);
    disableInput();
    auto now = observe();
    bool mismatch = std::abs(now.x - snapshot->observation.x) > .05 ||
        std::abs(now.y - snapshot->observation.y) > .05;
    if (snapshot->observation.dual) {
        mismatch = mismatch || !now.dual ||
            std::abs(now.x2 - snapshot->observation.x2) > .05 ||
            std::abs(now.y2 - snapshot->observation.y2) > .05;
    }
    if (mismatch) {
        m_error = "This level cannot restore simulation checkpoints reliably.";
        return false;
    }
    return true;
}

void GameSession::onDeath(PlayerObject* player, GameObject* object) {
    ++m_deathLogs;
    // step() increments m_tick after the update that caused this death.
    const std::uint32_t tick = m_stepping ? m_tick + 1 : m_tick;
    // Log the first deaths and every death that gets further than all before,
    // with enough detail to diagnose them from the log alone.
    const bool detailed = m_deathLogs <= 3 || tick > m_deathDetailTick;
    if (tick > m_deathDetailTick) m_deathDetailTick = tick;
    if (detailed) {
        auto const anticheat = object && m_layer && object == m_layer->m_anticheatSpike;
        if (object) {
            log::info("Route Pilot sim death #{} at tick {}: object {}{} at ({:.1f}, {:.1f}); player ({:.1f}, {:.1f}) mode {}.",
                m_deathLogs, tick, object->m_objectID, anticheat ? " (anticheat)" : "",
                object->getPositionX(), object->getPositionY(),
                player ? player->getPositionX() : 0.f, player ? player->getPositionY() : 0.f,
                player ? playerMode(player) : 255u);
        } else {
            // Without a kill object, the nearest objects tell whether this was
            // a collision or a bounds/logic death.
            std::string nearby;
            if (m_layer && m_layer->m_objects && player) {
                const auto px = player->getPositionX();
                const auto py = player->getPositionY();
                int listed = 0;
                for (auto candidate : CCArrayExt<GameObject*>(m_layer->m_objects)) {
                    if (!candidate) continue;
                    const auto ox = candidate->getPositionX();
                    const auto oy = candidate->getPositionY();
                    if (std::abs(ox - px) > 45.f || std::abs(oy - py) > 45.f) continue;
                    nearby += listed == 0 ? " near" : "";
                    nearby += " " + std::to_string(candidate->m_objectID) + "(" +
                              std::to_string(static_cast<int>(ox)) + "," +
                              std::to_string(static_cast<int>(oy)) + ",type" +
                              std::to_string(static_cast<int>(candidate->m_objectType)) + ")";
                    if (++listed == 6) break;
                }
            }
            log::info("Route Pilot sim death #{} at tick {}: no kill object; player ({:.1f}, {:.1f}) mode {}{}.",
                m_deathLogs, tick,
                player ? player->getPositionX() : 0.f, player ? player->getPositionY() : 0.f,
                player ? playerMode(player) : 255u, nearby);
        }
    }
    m_dead = true;
    m_layer->m_playerDied = true;
    if (player) player->m_isDead = true;
    m_lastDeath.valid = true;
    m_lastDeath.tick = tick;
    if (player) {
        m_lastDeath.x = player->getPositionX();
        m_lastDeath.y = player->getPositionY();
    }
    m_lastDeath.objectId = object ? static_cast<int>(object->m_objectID) : -1;
    if (object) {
        m_lastDeath.objectX = object->getPositionX();
        m_lastDeath.objectY = object->getPositionY();
    }
}

void GameSession::onComplete() {
    m_complete = true;
    if (m_layer) m_layer->m_hasCompletedLevel = true;
}

void GameSession::setPresentation(bool visible) {
    m_presenting = visible;
    if (!m_layer || !m_host) return;
    Context context(*this);
    m_layer->setVisible(visible);
    m_layer->setZOrder(0);
    m_layer->m_isSilent = !visible;
    m_layer->m_skipAudioStep = !visible;
    if (visible) {
        // The isolated host is not parented to the page by default. Attach it
        // to the running scene so Watch actually renders the simulation.
        if (!m_host->getParent()) {
            auto scene = CCDirector::get()->getRunningScene();
            if (scene) {
                // begin() manually entered the host. Re-enter it through the
                // scene lifecycle instead of leaving it running twice.
                if (m_host->isRunning()) m_host->onExit();
                scene->addChild(m_host, -1000);
            }
        }
        m_layer->updateTestModeLabel();
        // The hidden simulation was prepared silently. Restore its own level
        // audio now that the user can watch it; death SFX alone would otherwise
        // play because music was never started.
        m_layer->prepareMusic(false);
        m_layer->startMusic();
    }
}

// Sessions are created only after an explicit Route Pilot action and reused
// across retries. The level page owns their lifetime, never an idle prewarm.
namespace {
    // Keep native resources alive until a safe main-thread teardown.
    // Do not invoke engine code from the DLL's process-detach destructors.
    auto& s_session = *new std::shared_ptr<GameSession>;
    auto& s_sessionFingerprint = *new std::string;
    auto& s_pageHost = *new Ref<CCNode>;

    void queueSessionClose(std::shared_ptr<GameSession> old) {
        if (!old) return;
        // Destroying thousands of level nodes can race with main-thread UI
        // callbacks queued by other mods. Keep the session alive through this
        // frame and tear it down after the queue has drained.
        Loader::get()->queueInMainThread([session = std::move(old)] {
            auto closedLayer = session->layer();
            session->close();
            // Native PlayLayer teardown can pause the shared engine. Restore
            // audio only after that teardown, not before the queued close.
            restoreMenuAudio(closedLayer);
        });
    }
}

void pilot::setSessionHost(CCNode* host) {
    if (shuttingDown) return;
    if (s_pageHost.data() == host) return;
    releaseSession();
    s_pageHost = host;
}

void pilot::clearSessionHost(CCNode* expected) {
    if (s_pageHost.data() != expected) return;
    releaseSessionDeferred();
    s_pageHost = nullptr;
}

bool pilot::isSessionHost(CCNode* host) { return s_pageHost.data() == host; }
CCNode* pilot::sessionHost() { return s_pageHost.data(); }

std::shared_ptr<GameSession> pilot::acquireSession(GJGameLevel* level) {
    if (!automationAvailable() || shuttingDown || !level) return nullptr;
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
    if (!session->begin()) {
        log::warn("Route Pilot could not start the simulation: {}", session->error());
        return nullptr;
    }
    s_sessionFingerprint = levelFingerprint(level);
    s_session = std::move(session);
    log::info("Route Pilot simulation ready for fingerprint {}.", s_sessionFingerprint);
    return s_session;
}

void pilot::releaseSession() {
    auto old = std::move(s_session);
    s_sessionFingerprint.clear();
    if (old) old->close();
}

void pilot::releaseSessionDeferred() {
    auto old = std::move(s_session);
    s_sessionFingerprint.clear();
    queueSessionClose(std::move(old));
}

void pilot::releaseSessionDeferred(std::shared_ptr<GameSession>&& session) {
    // An empty popup handle means that onClose already released it. It must
    // not turn into a second, global release during the later onExit call.
    if (!session) return;
    if (s_session && s_session.get() == session.get()) {
        s_session.reset();
        s_sessionFingerprint.clear();
    }
    queueSessionClose(std::move(session));
}

void pilot::shutdownSessions() {
    if (shuttingDown) return;
    shuttingDown = true;
    // The director can end while other mods still have callbacks queued for
    // this PlayLayer. Defer destruction instead of leaving a native UAF that
    // makes Steam think the crashed game is still running.
    releaseSessionDeferred();
    s_pageHost = nullptr;
}

void pilot::resetShutdown() {
    shuttingDown = false;
}

void pilot::restoreMenuAudio(PlayLayer* closedLayer) {
    if (shuttingDown) return;
    // When a real level is taking over (its PlayLayer::init flipped
    // gameplayActive back on before this cached session was released), the
    // level owns audio and the view: starting menu music here would play it
    // over gameplay, and forcing the cursor visible would fight the level.
    if (foregroundGameplayActive(closedLayer)) return;
    cocosShowCursor(true);
    if (auto engine = FMODAudioEngine::get()) {
        bool wasPaused = engine->m_allAudioPaused || engine->m_globalChannelPaused;
        if (engine->m_globalChannel) {
            bool channelPaused = false;
            if (engine->m_globalChannel->getPaused(&channelPaused) == FMOD_OK && channelPaused) {
                wasPaused = true;
            }
        }
        // Hidden native resets can set these inline, bypassing the audio
        // hooks. fadeInMenuMusic alone does not clear a paused global group.
        engine->m_allAudioPaused = false;
        engine->m_globalChannelPaused = false;
        if (engine->m_globalChannel) engine->m_globalChannel->setPaused(false);
        if (wasPaused) log::info("Route Pilot restored audio paused by the hidden simulation.");
    }
    if (auto manager = GameManager::get()) {
        manager->fadeInMenuMusic();
    }
}

} // namespace pilot
