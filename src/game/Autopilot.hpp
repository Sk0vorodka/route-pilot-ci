#pragma once

#include "RouteCursor.hpp"
#include "replay/RouteStore.hpp"
#include <Geode/binding/LevelInfoLayer.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include <functional>

namespace pilot {

bool readyRoute(GJGameLevel* level, SavedRoute const& route, PlayLayer const* studyLayer);
bool launchPreparedRoute(cocos2d::CCObject* sender);
void onNativePlay(LevelInfoLayer* page);
void autopilotNativePlayStep(LevelInfoLayer* page, std::function<void()> const& createScene);
void registerAutopilotPage(LevelInfoLayer* page);
void clearAutopilotPage(LevelInfoLayer* expected);
void disarmAutopilot(char const* reason);
void shutdownAutopilot();

// Uses the native replay-seed branch during reset only. No native replay
// commands are supplied; useReplay is restored before gameplay resumes.
bool withNativeResetSeed(PlayLayer* layer, std::uint64_t seed,
                         std::function<void()> const& reset);

bool claimAutopilot(PlayLayer* layer, GJGameLevel* level);
void autopilotSetup(PlayLayer* layer);
void autopilotBeforeTick(GJBaseGameLayer* layer, float dt, bool half, bool last);
bool autopilotOwns(GJBaseGameLayer* layer);
bool autopilotInjecting();
bool autopilotStatsSuppressed();
void autopilotAfterNativeExit(PlayLayer* layer);
void autopilotReset(PlayLayer* layer, std::function<void()> const& reset);
void autopilotDied(PlayLayer* layer);
void autopilotCompleted(PlayLayer* layer);
void autopilotQuit(PlayLayer* layer);

} // namespace pilot
