#include "GameSession.hpp"
#include "Autopilot.hpp"

#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/GJGameLevel.hpp>
#include <Geode/modify/GameStatsManager.hpp>
#include <Geode/modify/GameManager.hpp>
#include <Geode/modify/FMODAudioEngine.hpp>
#include <Geode/binding/PlayerObject.hpp>

#include <unordered_set>

using namespace geode::prelude;
using pilot::GameSession;

namespace {
bool suppressNativeStats() {
    return GameSession::automated() || pilot::autopilotStatsSuppressed();
}
}

class $modify(PilotPlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        bool claimed = pilot::claimAutopilot(this, level);
        bool initialized = PlayLayer::init(level, dontCreateObjects);
        if (!initialized && claimed) {
            pilot::autopilotQuit(this);
            pilot::autopilotAfterNativeExit(this);
        }
        return initialized;
    }

    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();
        if (auto session = GameSession::active()) session->onSetup(this);
        pilot::autopilotSetup(this);
    }

    void onExit() override {
        pilot::autopilotQuit(this);
        PlayLayer::onExit();
        // Keep the record policy alive through every native exit call. onQuit
        // deliberately leaves the marker until this final cocos lifecycle hook.
        pilot::autopilotAfterNativeExit(this);
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (auto session = GameSession::owner(this)) {
            // Run the native logic first: it early-returns for non-deaths
            // (the anticheat spike check at the spawn is one), so only a
            // genuine death may mark the search candidate dead. Marking
            // before the original ran killed every candidate at tick zero.
            const bool alreadyDead = m_playerDied || (player && player->m_isDead);
            PlayLayer::destroyPlayer(player, object);
            if (!alreadyDead && (m_playerDied || (player && player->m_isDead))) {
                session->onDeath(player, object);
            }
            return;
        }
        const bool alreadyDead = m_playerDied || (player && player->m_isDead);
        PlayLayer::destroyPlayer(player, object);
        if (!alreadyDead && (m_playerDied || (player && player->m_isDead))) pilot::autopilotDied(this);
    }

    void levelComplete() {
        if (auto session = GameSession::owner(this)) {
            session->onComplete();
            return;
        }
        pilot::autopilotCompleted(this);
        PlayLayer::levelComplete();
    }

    void playEndAnimationToPos(CCPoint position) {
        if (auto session = GameSession::owner(this)) {
            session->onComplete();
            return;
        }
        pilot::autopilotCompleted(this);
        PlayLayer::playEndAnimationToPos(position);
    }

    void playPlatformerEndAnimationToPos(CCPoint position, bool instant) {
        if (auto session = GameSession::owner(this)) {
            session->onComplete();
            return;
        }
        pilot::autopilotCompleted(this);
        PlayLayer::playPlatformerEndAnimationToPos(position, instant);
    }

    void resetLevel() {
        if (auto session = GameSession::owner(this); session && !session->allowReset()) return;
        pilot::autopilotReset(this, [this] { PlayLayer::resetLevel(); });
    }

    void processCheckpoints() {
        if (GameSession::owner(this)) return;
        PlayLayer::processCheckpoints();
    }

    void updateAttempts() {
        if (suppressNativeStats()) return;
        PlayLayer::updateAttempts();
    }

    void commitJumps() {
        if (suppressNativeStats()) return;
        PlayLayer::commitJumps();
    }

    void dtCommitPlaytime() {
        if (suppressNativeStats()) return;
        PlayLayer::dtCommitPlaytime();
    }

    void dtFlushCells() {
        if (suppressNativeStats()) return;
        PlayLayer::dtFlushCells();
    }

    void prepareMusic(bool dontWait) {
        if (GameSession::silent()) return;
        PlayLayer::prepareMusic(dontWait);
    }

    void startMusic() {
        if (GameSession::silent()) return;
        PlayLayer::startMusic();
        if (pilot::autopilotOwns(this) && m_level) {
            log::info("Native autopilot music started: song={} track={} practice={} test={}",
                m_level->m_songID, m_level->m_audioTrack, m_isPracticeMode, m_isTestMode);
        }
    }

    void onQuit() {
        if (GameSession::owner(this)) return;
        pilot::autopilotQuit(this);
        PlayLayer::onQuit();
    }
};

class $modify(PilotBaseLayer, GJBaseGameLayer) {
    void processCommands(float dt, bool half, bool last) {
        if (auto session = GameSession::owner(this)) session->beforePhysicsTick(dt, half, last);
        pilot::autopilotBeforeTick(this, dt, half, last);
        GJBaseGameLayer::processCommands(dt, half, last);
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        if (GameSession::owner(this) && !GameSession::injecting()) return;
        if (pilot::autopilotOwns(this) && !pilot::autopilotInjecting()) return;
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    // The hidden layer must never silence the whole engine, including the
    // menu music outside its own channels.
    void pauseAudio() {
        if (GameSession::silent()) return;
        GJBaseGameLayer::pauseAudio();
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
        if (suppressNativeStats()) return;
        GJGameLevel::savePercentage(percent, practice, clicks, attempts, valid);
    }
    void saveNewScore(int value, int type, int ticks, int clicks, int coins, std::string inputs, bool save) {
        if (suppressNativeStats()) return;
        GJGameLevel::saveNewScore(value, type, ticks, clicks, coins, inputs, save);
    }
};

class $modify(PilotGlobalStats, GameStatsManager) {
    void incrementStat(char const* key, int amount) {
        if (suppressNativeStats()) return;
        GameStatsManager::incrementStat(key, amount);
    }
    void completedLevel(GJGameLevel* level) {
        if (suppressNativeStats()) return;
        GameStatsManager::completedLevel(level);
    }
    void completedDemonLevel(GJGameLevel* level) {
        if (suppressNativeStats()) return;
        GameStatsManager::completedDemonLevel(level);
    }
    void completedStarLevel(GJGameLevel* level) {
        if (suppressNativeStats()) return;
        GameStatsManager::completedStarLevel(level);
    }
    int awardCurrencyForLevel(GJGameLevel* level) {
        if (suppressNativeStats()) return 0;
        return GameStatsManager::awardCurrencyForLevel(level);
    }
    void storeUserCoin(char const* key) {
        if (suppressNativeStats()) return;
        GameStatsManager::storeUserCoin(key);
    }
};

class $modify(PilotAchievements, GameManager) {
    void completedAchievement(std::string key) {
        if (suppressNativeStats()) return;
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
    // Geometry Dash 2.2 starts level music through these instead of
    // playMusic, so every entry point needs the same gate.
    void startMusic(int start, int end, int fadeIn, int fadeOut, bool loop,
                    int musicID, bool noResume, bool dontReset) {
        if (GameSession::silent()) return;
        FMODAudioEngine::startMusic(start, end, fadeIn, fadeOut, loop, musicID, noResume, dontReset);
    }
    void loadAndPlayMusic(std::string path, unsigned int time, int musicID) {
        if (GameSession::silent()) return;
        FMODAudioEngine::loadAndPlayMusic(path, time, musicID);
    }
    void loadMusic(std::string path, float speed, float unknown, float volume,
                   bool shouldLoop, int musicID, int channelID, bool dontReset) {
        if (GameSession::silent()) return;
        FMODAudioEngine::loadMusic(path, speed, unknown, volume, shouldLoop, musicID, channelID, dontReset);
    }
    void queueStartMusic(std::string audioFilename, float pitch, float unknown, float volume,
                         bool loop, int start, int end, int fadeIn, int fadeOut, int musicID,
                         bool unknown2, int channelID, bool noPrepare, bool dontReset) {
        if (GameSession::silent()) return;
        FMODAudioEngine::queueStartMusic(audioFilename, pitch, unknown, volume, loop, start, end,
            fadeIn, fadeOut, musicID, unknown2, channelID, noPrepare, dontReset);
    }
    void stopMusicNotInSet(std::unordered_set<int>& musicIDs) {
        if (GameSession::silent()) return;
        FMODAudioEngine::stopMusicNotInSet(musicIDs);
    }
    int playEffect(std::string path, float speed, float unknown, float volume) {
        if (GameSession::silent()) return 0;
        return FMODAudioEngine::playEffect(path, speed, unknown, volume);
    }
    int playEffectAdvanced(std::string path, float speed, float unknown, float volume, float pitch,
                           bool fastFourierTransform, bool reverb, int startMillis, int endMillis,
                           int fadeIn, int fadeOut, bool loopEnabled, int effectID, bool override,
                           bool noPreload, int channelID, int uniqueID, float minInterval, int sfxGroup) {
        if (GameSession::silent()) return 0;
        return FMODAudioEngine::playEffectAdvanced(path, speed, unknown, volume, pitch,
            fastFourierTransform, reverb, startMillis, endMillis, fadeIn, fadeOut, loopEnabled,
            effectID, override, noPreload, channelID, uniqueID, minInterval, sfxGroup);
    }
    int queuePlayEffect(std::string audioFilename, float speed, float unknown, float volume, float pitch,
                         bool fastFourierTransform, bool reverb, int start, int end, int fadeIn, int fadeOut,
                         bool loop, int effectID, bool override, int uniqueID, float minInterval, int group) {
        if (GameSession::silent()) return 0;
        return FMODAudioEngine::queuePlayEffect(audioFilename, speed, unknown, volume, pitch,
            fastFourierTransform, reverb, start, end, fadeIn, fadeOut, loop, effectID, override,
            uniqueID, minInterval, group);
    }
    void stopAllMusic(bool clear) {
        if (GameSession::silent()) return;
        FMODAudioEngine::stopAllMusic(clear);
    }
};
