#pragma once

#include <Geode/cocos/layers_scenes_transitions_nodes/CCLayer.h>

#include "replay/RouteStore.hpp"

#include <chrono>
#include <memory>

class CCMenuItemSpriteExtra;

namespace cocos2d {
class CCLabelBMFont;
}

namespace pilot {

class GameSession;

// Shared by cache validation and visible replay. Completion must agree with
// the end of the saved input stream, including a possible zero-tick route.
class RouteCursor {
public:
    enum class Status { Running, Complete, Mismatch };

    bool reset(GameSession& session, SavedRoute const& route);
    Status status(Route const& actions) const;
    Status step(GameSession& session, Route const& actions);
    Observation const& observation() const { return m_observation; }

private:
    std::size_t m_actionIndex = 0;
    std::uint32_t m_ticksInAction = 0;
    Observation m_observation;
};

class ReplayLayer final : public cocos2d::CCLayer {
public:
    static ReplayLayer* create(GJGameLevel* level, SavedRoute route);
    ~ReplayLayer() override;

private:
    enum class Phase { Loading, Playing, Paused, Complete, Mismatch, Error, Leaving };

    bool init(GJGameLevel* level, SavedRoute route);
    void update(float dt) override;
    void onExit() override;
    void keyDown(cocos2d::enumKeyCodes key, double timestamp) override;
    void keyBackClicked() override;

    void startPlayback();
    void handleRouteStatus(RouteCursor::Status status);
    void setPhase(Phase phase, char const* detail);
    void stopPlayback(Phase phase, char const* detail);
    void onPauseResume(cocos2d::CCObject*);
    void onRestart(cocos2d::CCObject*);
    void onBack(cocos2d::CCObject*);

    SavedRoute m_route;
    RouteCursor m_cursor;
    std::unique_ptr<GameSession> m_session;
    Phase m_phase = Phase::Loading;
    std::chrono::steady_clock::time_point m_loadingStarted{};
    double m_accumulator = 0.0;
    bool m_musicPaused = false;
    cocos2d::CCLabelBMFont* m_statusLabel = nullptr;
    CCMenuItemSpriteExtra* m_pause = nullptr;
    CCMenuItemSpriteExtra* m_restart = nullptr;
    CCMenuItemSpriteExtra* m_back = nullptr;
};

} // namespace pilot
