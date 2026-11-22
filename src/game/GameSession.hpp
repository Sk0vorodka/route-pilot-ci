#pragma once

#include <Geode/Geode.hpp>
#include <Geode/binding/CheckpointObject.hpp>
#include <Geode/binding/GJGameLevel.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include "core/Search.hpp"

#include <memory>
#include <string>

namespace pilot {

inline constexpr float TickSeconds = 1.f / 240.f;
inline constexpr std::uint32_t RouteFormat = 1;

class GameSession final : public Simulator {
public:
    explicit GameSession(GJGameLevel* level);
    ~GameSession() override;

    bool begin(cocos2d::CCNode* host);
    void pumpLoading();
    bool ready() const override;
    bool reset() override;
    Observation observe() const override;
    std::shared_ptr<Snapshot> capture() override;
    bool restore(std::shared_ptr<Snapshot> const& snapshot) override;
    Observation step(std::uint8_t mask) override;
    void setPresentation(bool visible);
    void releaseInputs();
    void withContext(std::function<void()> const& fn);
    // Stops the hidden layer from running on its own after the page's
    // onEnter cascade re-entered it (for example after closing a replay).
    void quiesce();

    PlayLayer* layer() const { return m_layer; }
    GJGameLevel* level() const { return m_level; }
    std::string const& error() const { return m_error; }
    std::uint64_t seed() const { return m_seed; }
    void setSeed(std::uint64_t seed) { m_seed = seed; }
    std::uint32_t tick() const { return m_tick; }
    bool presenting() const { return m_presenting; }

    static GameSession* active();
    static GameSession* owner(GJBaseGameLayer* layer);
    static bool automated();
    static bool silent();
    static bool injecting();
    static bool constructing();
    void onSetup(PlayLayer* layer);
    void onDeath(PlayerObject* player, GameObject* object);
    void onComplete();
    bool allowReset() const { return m_allowReset; }

private:
    class Context;
    class GameSnapshot;
    geode::Ref<GJGameLevel> m_level;
    geode::Ref<PlayLayer> m_layer;
    geode::Ref<cocos2d::CCScheduler> m_scheduler;
    geode::Ref<cocos2d::CCActionManager> m_actions;
    // Strong reference: a session can outlive its host page (the page is
    // destroyed while the cached session idles), and begin() must never run
    // addChild on a dangling host — that was the crash on level switching.
    geode::Ref<cocos2d::CCNode> m_host;
    std::string m_error;
    std::uint64_t m_seed = 0x7152719u;
    std::uint32_t m_tick = 0;
    std::uint8_t m_held = 0;
    std::uint32_t m_deathLogs = 0;
    bool m_savedGameplayActive = false;
    bool m_ready = false;
    bool m_dead = false;
    bool m_complete = false;
    bool m_presenting = false;
    bool m_allowReset = false;
    bool m_entered = false;
    bool m_injecting = false;
    bool m_constructing = false;

    void applyMask(std::uint8_t mask, bool force = false);
    void disableInput();
    void clearTerminal();
};

// One hidden simulation per level page. The LevelInfoLayer hooks register the
// page as the host and release the session when it closes, so the expensive
// PlayLayer load/teardown never runs inside a button click.
std::shared_ptr<GameSession> acquireSession(GJGameLevel* level);
void releaseSession();
void setSessionHost(cocos2d::CCNode* host);
// Undoes audio side effects the hidden layer's enter/teardown can leave on
// the global engine (for example a paused menu music channel).
void restoreMenuAudio();

} // namespace pilot
