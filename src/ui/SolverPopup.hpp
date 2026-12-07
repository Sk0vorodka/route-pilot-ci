#pragma once

#include <Geode/ui/Popup.hpp>

#include "replay/ReplayLayer.hpp"

#include <chrono>
#include <fstream>
#include <memory>
#include <optional>
#include <string>

class ButtonSprite;

namespace geode {
class ProgressBar;
}

namespace pilot {

class SolverPopup final : public geode::Popup {
public:
    static SolverPopup* create(GJGameLevel* level);
    ~SolverPopup() override;
    void onClose(cocos2d::CCObject* sender) override;

private:
    using Clock = std::chrono::steady_clock;
    enum class Phase {
        Loading, TestingHold, Searching, ValidatingCache, ValidatingSearch,
        RecordingRoute, Solved, Limit, Error, Closing
    };

    bool init(GJGameLevel* level);
    void update(float dt) override;
    void onExit() override;

    void beginAttempt(bool tryCache);
    void pumpLoading();
    void startSearch(char const* detail);
    void startBeamSearch(char const* detail, Route seed = {});
    void pumpHold();
    void pumpSearch();
    void pumpCachedRoute();
    void pumpRecording();
    void acceptRoute(SavedRoute route, bool fromCache);
    void finishRoute(SavedRoute route, bool fromCache);
    void finish(Phase phase, char const* detail);
    void setPhase(Phase phase, char const* title, char const* detail);
    void refreshStats();
    void keepMenuMusic();
    void stopSearch();
    // Diagnostics written to repair-probes.jsonl in the mod save directory:
    // one line per repair candidate, then the objects near the deepest death.
    void openProbeLog();
    void logProbe(RepairProbe const& probe);
    void dumpFrontier();
    void onRetry(cocos2d::CCObject*);
    void onPlay(cocos2d::CCObject*);
    void onSelfTest(cocos2d::CCObject*);

    geode::Ref<GJGameLevel> m_level;
    std::shared_ptr<GameSession> m_session;
    std::unique_ptr<Search> m_search;
    std::optional<SavedRoute> m_cached;
    std::optional<SavedRoute> m_candidate;
    std::optional<SavedRoute> m_verified;
    ValidationCursor m_cursor;
    Phase m_phase = Phase::Loading;
    Clock::time_point m_started{};
    Clock::time_point m_deadline{};
    std::chrono::milliseconds m_workSlice{8};
    std::chrono::seconds m_timeLimit{180};
    std::size_t m_frontierSize = 256;
    int m_recordRetries = 0;
    float m_chunkBest = 0.f;
    int m_chunkRestarts = 0;
    std::uint32_t m_loggedDeathTick = 0; // Throttles the frontier death log.
    float m_loggedFrontier = -1.f;
    Clock::time_point m_lastImprovement{};
    Clock::time_point m_lastStallLog{};
    float m_heartbeatBest = 0.f;
    std::ofstream m_probeLog;
    std::size_t m_probeLines = 0;
    std::uint32_t m_warmupFrames = 0;
    std::uint64_t m_seed = 0x7152719u;
    std::string m_fingerprint;
    bool m_tryCache = false;
    bool m_cacheRoutes = true;
    bool m_updating = false;
    bool m_musicSeen = false;
    Clock::time_point m_lastMusicCheck{};
    SearchStats m_stats;

    cocos2d::CCLabelBMFont* m_phaseLabel = nullptr;
    cocos2d::CCLabelBMFont* m_detailLabel = nullptr;
    cocos2d::CCLabelBMFont* m_bestLabel = nullptr;
    cocos2d::CCLabelBMFont* m_exploredLabel = nullptr;
    cocos2d::CCLabelBMFont* m_elapsedLabel = nullptr;
    geode::ProgressBar* m_progress = nullptr;
    CCMenuItemSpriteExtra* m_retry = nullptr;
    CCMenuItemSpriteExtra* m_play = nullptr;
};

} // namespace pilot
