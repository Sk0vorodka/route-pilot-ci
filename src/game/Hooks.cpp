#include "GameSession.hpp"

#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/GJGameLevel.hpp>
#include <Geode/modify/GameStatsManager.hpp>
#include <Geode/modify/GameManager.hpp>
#include <Geode/modify/FMODAudioEngine.hpp>
#include <Geode/binding/PlayerObject.hpp>

using namespace geode::prelude;
using pilot::GameSession;

class $modify(PilotPlayLayer, PlayLayer) {
    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();
        if (auto session = GameSession::active()) session->onSetup(this);
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (auto session = GameSession::owner(this)) {
            session->onDeath(player);
            return;
        }
        PlayLayer::destroyPlayer(player, object);
    }

    void levelComplete() {
        if (auto session = GameSession::owner(this)) {
            session->onComplete();
            return;
        }
        PlayLayer::levelComplete();
    }

    void playEndAnimationToPos(CCPoint position) {
        if (auto session = GameSession::owner(this)) {
            session->onComplete();
            return;
        }
        PlayLayer::playEndAnimationToPos(position);
    }

    void playPlatformerEndAnimationToPos(CCPoint position, bool instant) {
        if (auto session = GameSession::owner(this)) {
            session->onComplete();
            return;
        }
        PlayLayer::playPlatformerEndAnimationToPos(position, instant);
    }

    void resetLevel() {
        if (auto session = GameSession::owner(this); session && !session->allowReset()) return;
        PlayLayer::resetLevel();
    }

    void processCheckpoints() {
        if (GameSession::owner(this)) return;
        PlayLayer::processCheckpoints();
    }

    void updateAttempts() {
        if (GameSession::automated()) return;
        PlayLayer::updateAttempts();
    }

    void commitJumps() {
        if (GameSession::automated()) return;
        PlayLayer::commitJumps();
    }

    void dtCommitPlaytime() {
        if (GameSession::automated()) return;
        PlayLayer::dtCommitPlaytime();
    }

    void dtFlushCells() {
        if (GameSession::automated()) return;
        PlayLayer::dtFlushCells();
    }

    void prepareMusic(bool dontWait) {
        if (GameSession::silent()) return;
        PlayLayer::prepareMusic(dontWait);
    }

    void startMusic() {
        if (GameSession::silent()) return;
        PlayLayer::startMusic();
    }

    void onQuit() {
        if (GameSession::owner(this)) return;
        PlayLayer::onQuit();
    }
};

class $modify(PilotBaseLayer, GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        if (GameSession::owner(this) && !GameSession::injecting()) return;
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void activateSFXTrigger(SFXTriggerGameObject* object) {
        if (GameSession::silent()) return;
        GJBaseGameLayer::activateSFXTrigger(object);
    }

    void activateSFXEditTrigger(SFXTriggerGameObject* object) {
        if (GameSession::silent()) return;
        GJBaseGameLayer::activateSFXEditTrigger(object);
    }

    void activateSongTrigger(SongTriggerGameObject* object) {
        if (GameSession::silent()) return;
        GJBaseGameLayer::activateSongTrigger(object);
    }

    void activateSongEditTrigger(SongTriggerGameObject* object) {
        if (GameSession::silent()) return;
        GJBaseGameLayer::activateSongEditTrigger(object);
    }
};

class $modify(PilotLevelStats, GJGameLevel) {
    void savePercentage(int percent, bool practice, int clicks, int attempts, bool valid) {
        if (GameSession::automated()) return;
        GJGameLevel::savePercentage(percent, practice, clicks, attempts, valid);
    }
    void saveNewScore(int value, int type, int ticks, int clicks, int coins, std::string inputs, bool save) {
        if (GameSession::automated()) return;
        GJGameLevel::saveNewScore(value, type, ticks, clicks, coins, inputs, save);
    }
};

class $modify(PilotGlobalStats, GameStatsManager) {
    void incrementStat(char const* key, int amount) {
        if (GameSession::automated()) return;
        GameStatsManager::incrementStat(key, amount);
    }
    void completedLevel(GJGameLevel* level) {
        if (GameSession::automated()) return;
        GameStatsManager::completedLevel(level);
    }
    void completedDemonLevel(GJGameLevel* level) {
        if (GameSession::automated()) return;
        GameStatsManager::completedDemonLevel(level);
    }
    void completedStarLevel(GJGameLevel* level) {
        if (GameSession::automated()) return;
        GameStatsManager::completedStarLevel(level);
    }
    int awardCurrencyForLevel(GJGameLevel* level) {
        if (GameSession::automated()) return 0;
        return GameStatsManager::awardCurrencyForLevel(level);
    }
    void storeUserCoin(char const* key) {
        if (GameSession::automated()) return;
        GameStatsManager::storeUserCoin(key);
    }
};

class $modify(PilotAchievements, GameManager) {
    void completedAchievement(std::string key) {
        if (GameSession::automated()) return;
        GameManager::completedAchievement(key);
    }
};

class $modify(PilotAudio, FMODAudioEngine) {
    void loadAudioState(FMODAudioState& state) {
        if (GameSession::silent()) return;
        FMODAudioEngine::loadAudioState(state);
    }
    void playMusic(std::string path, bool loop, float fade, int channel) {
        if (GameSession::silent()) return;
        FMODAudioEngine::playMusic(path, loop, fade, channel);
    }
    int playEffect(std::string path, float speed, float unknown, float volume) {
        if (GameSession::silent()) return 0;
        return FMODAudioEngine::playEffect(path, speed, unknown, volume);
    }
    void stopAllMusic(bool clear) {
        if (GameSession::silent()) return;
        FMODAudioEngine::stopAllMusic(clear);
    }
};
