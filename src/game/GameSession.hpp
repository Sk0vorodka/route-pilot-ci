#pragma once

#include <Geode/Geode.hpp>
#include <Geode/binding/GJGameLevel.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include "core/Search.hpp"
#include "game/ModCoexistence.hpp"

#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace pilot {

inline constexpr float TickSeconds = 1.f / 240.f;
inline constexpr std::uint32_t RouteFormat = 2;

class GameSession final : public Simulator {
public:
    explicit GameSession(GJGameLevel* level);
    ~GameSession() override;

    bool begin();
    void close();
    void pumpLoading();
    bool ready() const override;
    bool reset() override;
    Observation observe() const override;
    std::shared_ptr<Snapshot> capture() override;
    bool restore(std::shared_ptr<Snapshot> const& snapshot) override;
    void clearError() override { m_error.clear(); }
    Observation step(std::uint8_t mask) override;
    void setPresentation(bool visible);
    void releaseInputs();
    void withContext(std::function<void()> const& fn);
    // Keeps updates manual on the private scheduler.
    void quiesce();

    PlayLayer* layer() const { return m_layer; }
    GJGameLevel* level() const { return m_level; }
    std::string const& error() const { return m_fatal.empty() ? m_error : m_fatal; }
    std::uint64_t seed() const { return m_seed; }
    void setSeed(std::uint64_t seed) { m_seed = seed; }
    std::uint32_t tick() const { return m_tick; }
    bool presenting() const { return m_presenting; }

    struct DeathTrace {
        bool valid = false;
        std::uint32_t tick = 0;
        double x = 0;
        double y = 0;
        int objectId = -1;
        double objectX = 0, objectY = 0;
    };

    static GameSession* active();
    static GameSession* owner(GJBaseGameLayer* layer);
    static bool automated();
    static bool silent();
    static bool injecting();
    static bool constructing();
    DeathTrace const& lastDeath() const { return m_lastDeath; }
    void onSetup(PlayLayer* layer);
    void onDeath(PlayerObject* player, GameObject* object);
    void onComplete();
    void beforePhysicsTick(float dt, bool half, bool last);
    bool allowReset() const { return m_allowReset; }

private:
    class Context;
    class GameSnapshot;
    geode::Ref<GJGameLevel> m_level;
    geode::Ref<PlayLayer> m_layer;
    geode::Ref<cocos2d::CCScheduler> m_scheduler;
    geode::Ref<cocos2d::CCActionManager> m_actions;
    // The isolated host is never a page or a replay's owning node.
    geode::Ref<cocos2d::CCNode> m_host;
    // Keeps other mods' hooks out of the hidden level while it exists.
    std::optional<HookSuspension> m_hookSuspension;
    std::string m_error;
    // reset()/restore() clear m_error for ordinary retries, but a repeatedly
    // failing simulation must stay visible to the popup as a fatal error.
    std::string m_fatal;
    std::uint32_t m_simFailures = 0;
    std::uint64_t m_seed = 0x7152719u;
    std::uint32_t m_tick = 0;
    std::uint8_t m_held = 0;
    std::uint8_t m_pendingMask = 0;
    std::uint32_t m_stepCalls = 0;
    std::uint32_t m_tickLogs = 0;
    bool m_stepping = false;
    std::uint32_t m_deathLogs = 0;
    // Furthest tick whose death was logged in detail.
    std::uint32_t m_deathDetailTick = 0;
    DeathTrace m_lastDeath;
    bool m_savedGameplayActive = false;
    bool m_ready = false;
    bool m_dead = false;
    bool m_complete = false;
    bool m_presenting = false;
    bool m_allowReset = false;
    bool m_entered = false;
    bool m_injecting = false;
    bool m_constructing = false;
    bool m_closed = false;

    struct EffectObject {
        int id;
        float x;
        float y;
    };
    std::vector<EffectObject> m_effectObjects;
    float m_levelEndX = 0.f; // Max native object x + 340, platformer progress fallback.

    struct HazardRect {
        int id;
        float x, y, w, h;
    };
    // Lazily collected native hazard hitboxes near the player's path. Used
    // only as a search heuristic; collision itself stays fully native.
    std::vector<HazardRect> m_hazards;
    mutable float m_lastHazardY = 0.f;
    std::unordered_set<std::uint64_t> m_hazardKeys;
    float m_hazardScanX = -1e9f;

    void prepareEffectObjects();
    void updateEffectProximity(Observation& result) const;
    void scanHazardsAhead();
    float hazardDistance(float x, float y) const;
    void applyMask(std::uint8_t mask, bool force = false);
    void disableInput();
    void clearTerminal();
};

// Page identity controls lifetime, but the simulation has its own host.
std::shared_ptr<GameSession> acquireSession(GJGameLevel* level);
void releaseSession();
void releaseSessionDeferred();
void releaseSessionDeferred(std::shared_ptr<GameSession>&& session);
void shutdownSessions();
void resetShutdown();
void setSessionHost(cocos2d::CCNode* host);
void clearSessionHost(cocos2d::CCNode* expected);
bool isSessionHost(cocos2d::CCNode* host);
cocos2d::CCNode* sessionHost();
// Undoes audio side effects the hidden layer's enter/teardown can leave on
// the global engine (for example a paused menu music channel).
void restoreMenuAudio(PlayLayer* closedLayer = nullptr);

} // namespace pilot
