#include "replay/ReplayLayer.hpp"

#include "game/GameSession.hpp"

#include <Geode/binding/ButtonSprite.hpp>
#include <Geode/binding/CCMenuItemSpriteExtra.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/binding/GameManager.hpp>

#include <algorithm>
#include <cmath>
#include <exception>
#include <utility>

using namespace geode::prelude;
using namespace std::chrono_literals;

namespace pilot {
namespace {

using Clock = std::chrono::steady_clock;
constexpr double TickDuration = 1.0 / 240.0;
constexpr double MaxAccumulatedTime = .1;
constexpr int MaxTicksPerFrame = 32;

CCMenuItemSpriteExtra* addButton(CCMenu* menu, char const* text, char const* id,
                                char const* bg, float x, CCObject* target,
                                SEL_MenuHandler callback) {
    auto sprite = ButtonSprite::create(text, 76, 0, .52f, true, "bigFont.fnt", bg, 29.f);
    if (!sprite) return nullptr;
    auto button = CCMenuItemSpriteExtra::create(sprite, target, callback);
    if (!button) return nullptr;
    button->setID(id);
    button->setPosition({x, 20.f});
    menu->addChild(button);
    return button;
}

} // namespace

bool RouteCursor::reset(GameSession& session, SavedRoute const& route) {
    m_actionIndex = 0;
    m_ticksInAction = 0;
    session.setSeed(route.seed);
    if (!session.reset()) {
        m_observation = {};
        m_observation.alive = false;
        return false;
    }
    m_observation = session.observe();
    return true;
}

RouteCursor::Status RouteCursor::status(Route const& actions) const {
    const bool atEnd = m_actionIndex == actions.size();
    if (m_observation.complete && atEnd) return Status::Complete;
    if (m_observation.complete || !m_observation.alive || atEnd) return Status::Mismatch;
    return Status::Running;
}

RouteCursor::Status RouteCursor::step(GameSession& session, Route const& actions) {
    auto current = status(actions);
    if (current != Status::Running) return current;
    auto const& action = actions[m_actionIndex];
    if (action.ticks == 0 || action.mask > 63) return Status::Mismatch;
    m_observation = session.step(action.mask);
    if (++m_ticksInAction == action.ticks) {
        ++m_actionIndex;
        m_ticksInAction = 0;
    }
    return status(actions);
}

ReplayLayer* ReplayLayer::create(GJGameLevel* level, SavedRoute route) {
    auto replay = new ReplayLayer;
    if (replay->init(level, std::move(route))) {
        replay->autorelease();
        return replay;
    }
    delete replay;
    return nullptr;
}

ReplayLayer::~ReplayLayer() = default;

bool ReplayLayer::init(GJGameLevel* level, SavedRoute route) {
    if (!level || !CCLayer::init()) return false;
    setID("route-pilot-replay");
    m_route = std::move(route);

    auto size = CCDirector::get()->getWinSize();
    auto banner = CCLayerColor::create({12, 19, 29, 208}, 234.f, 50.f);
    if (!banner) return false;
    banner->setPosition({(size.width - 234.f) / 2.f, size.height - 55.f});
    addChild(banner, 10);

    auto title = CCLabelBMFont::create("AUTO REPLAY", "goldFont.fnt");
    title->setScale(.57f);
    title->setPosition({117.f, 37.f});
    banner->addChild(title);

    auto note = CCLabelBMFont::create("No progress saved", "chatFont.fnt");
    note->setColor({213, 226, 241});
    note->setPosition({117.f, 22.f});
    note->setScale(.83f);
    banner->addChild(note);

    m_statusLabel = CCLabelBMFont::create("Loading replay...", "chatFont.fnt");
    m_statusLabel->setPosition({117.f, 9.f});
    banner->addChild(m_statusLabel);

    auto menu = CCMenu::create();
    if (!menu) return false;
    menu->setID("route-pilot-replay-controls");
    menu->setPosition({0.f, 0.f});
    addChild(menu, 10);
    m_pause = addButton(menu, "Pause", "route-pilot-pause", "GJ_button_02.png", size.width - 209.f,
                        this, menu_selector(ReplayLayer::onPauseResume));
    m_restart = addButton(menu, "Restart", "route-pilot-restart", "GJ_button_05.png", size.width - 129.f,
                          this, menu_selector(ReplayLayer::onRestart));
    m_back = addButton(menu, "Back", "route-pilot-back", "GJ_button_06.png", size.width - 49.f,
                       this, menu_selector(ReplayLayer::onBack));
    if (!m_pause || !m_restart || !m_back) return false;

    try {
        m_session = std::make_unique<GameSession>(level);
    } catch (std::exception const& error) {
        log::warn("Route Pilot could not create a replay session: {}", error.what());
        return false;
    }
    m_loadingStarted = Clock::now();
    setPhase(Phase::Loading, "Loading replay...");
    setKeypadEnabled(true);
    setKeyboardEnabled(true);
    scheduleUpdate();
    return true;
}

void ReplayLayer::update(float dt) {
    try {
        if (m_phase == Phase::Loading) {
            // Attach only after entering the scene so the game layer receives
            // one onEnter and registers with its private scheduler.
            if (!m_session->layer() && !m_session->begin(this)) {
                stopPlayback(Phase::Error, "Could not load the replay.");
                m_session.reset();
                return;
            }
            m_session->pumpLoading();
            if (m_session->ready()) {
                m_session->setPresentation(true);
                startPlayback();
            } else if (!m_session->error().empty() || Clock::now() - m_loadingStarted >= 30s) {
                stopPlayback(Phase::Error, "Could not finish loading the replay.");
                m_session.reset();
            }
            return;
        }
        if (m_phase != Phase::Playing || !std::isfinite(dt) || dt <= 0.f) return;

        m_accumulator = std::min(MaxAccumulatedTime, m_accumulator + static_cast<double>(dt));
        for (int i = 0; i < MaxTicksPerFrame && m_accumulator >= TickDuration; ++i) {
            m_accumulator -= TickDuration;
            auto status = m_cursor.step(*m_session, m_route.actions);
            if (status != RouteCursor::Status::Running) {
                handleRouteStatus(status);
                break;
            }
        }
    } catch (std::exception const& error) {
        log::warn("Route Pilot replay failed: {}", error.what());
        stopPlayback(Phase::Error, "The replay simulation failed.");
        if (m_session && !m_session->presenting()) m_session.reset();
    } catch (...) {
        stopPlayback(Phase::Error, "The replay simulation failed.");
        if (m_session && !m_session->presenting()) m_session.reset();
    }
}

void ReplayLayer::startPlayback() {
    m_accumulator = 0.0;
    if (m_musicPaused) {
        FMODAudioEngine::get()->resumeAllMusic();
        m_musicPaused = false;
    }
    if (!m_cursor.reset(*m_session, m_route)) {
        stopPlayback(Phase::Error, "Could not reset the replay simulation.");
        return;
    }
    handleRouteStatus(m_cursor.status(m_route.actions));
}

void ReplayLayer::handleRouteStatus(RouteCursor::Status status) {
    switch (status) {
        case RouteCursor::Status::Running:
            setPhase(Phase::Playing, "Playing verified route");
            break;
        case RouteCursor::Status::Complete:
            stopPlayback(Phase::Complete, "Replay complete");
            break;
        case RouteCursor::Status::Mismatch:
            stopPlayback(Phase::Mismatch, "Replay mismatch. Playback stopped.");
            break;
    }
}

void ReplayLayer::setPhase(Phase phase, char const* detail) {
    m_phase = phase;
    m_statusLabel->setString(detail);
    m_statusLabel->limitLabelWidth(220.f, .78f, .55f);
    m_statusLabel->setColor(phase == Phase::Complete ? ccColor3B{151, 253, 128}
        : phase == Phase::Mismatch || phase == Phase::Error ? ccColor3B{255, 175, 117} : ccColor3B{130, 231, 251});

    const bool canPause = phase == Phase::Playing || phase == Phase::Paused;
    auto pauseSprite = static_cast<ButtonSprite*>(m_pause->getNormalImage());
    pauseSprite->setString(phase == Phase::Paused ? "Resume" : "Pause");
    pauseSprite->setColor(canPause ? ccColor3B{255, 255, 255} : ccColor3B{137, 137, 137});
    m_pause->updateSprite();
    m_pause->setEnabled(canPause);
    m_restart->setEnabled(phase != Phase::Loading && phase != Phase::Leaving && m_session && m_session->ready());
    m_back->setEnabled(phase != Phase::Leaving);
}

void ReplayLayer::stopPlayback(Phase phase, char const* detail) {
    m_accumulator = 0.0;
    if (m_session) {
        // Pausing freezes the private scheduler, so preserve the held mask and
        // pending inputs rather than altering the verified input stream.
        if (phase != Phase::Paused) m_session->releaseInputs();
        if (m_session->presenting() && !m_musicPaused) {
            FMODAudioEngine::get()->pauseAllMusic(false);
            m_musicPaused = true;
        }
    }
    setPhase(phase, detail);
}

void ReplayLayer::onPauseResume(CCObject*) {
    if (m_phase == Phase::Playing) {
        stopPlayback(Phase::Paused, "Paused");
    } else if (m_phase == Phase::Paused) {
        if (m_musicPaused) {
            FMODAudioEngine::get()->resumeAllMusic();
            m_musicPaused = false;
        }
        setPhase(Phase::Playing, "Playing verified route");
    }
}

void ReplayLayer::onRestart(CCObject*) {
    if (m_phase == Phase::Loading || m_phase == Phase::Leaving || !m_session || !m_session->ready()) return;
    try {
        m_session->releaseInputs();
        startPlayback();
    } catch (std::exception const& error) {
        log::warn("Route Pilot replay restart failed: {}", error.what());
        stopPlayback(Phase::Error, "Could not restart the replay.");
    } catch (...) {
        stopPlayback(Phase::Error, "Could not restart the replay.");
    }
}

void ReplayLayer::onBack(CCObject*) {
    if (m_phase == Phase::Leaving) return;
    stopPlayback(Phase::Leaving, "Returning to level info...");
    unscheduleUpdate();
    CCDirector::get()->popScene();
}

void ReplayLayer::keyDown(enumKeyCodes key, double) {
    if (key == KEY_Escape) keyBackClicked();
}

void ReplayLayer::keyBackClicked() {
    onBack(nullptr);
}

void ReplayLayer::onExit() {
    unscheduleUpdate();
    const bool restoreMenuMusic = m_session && m_session->presenting();
    m_session.reset();
    if (restoreMenuMusic) {
        FMODAudioEngine::get()->stopAllMusic(true);
        if (m_musicPaused) FMODAudioEngine::get()->resumeAllMusic();
        GameManager::get()->fadeInMenuMusic();
    }
    CCLayer::onExit();
}

} // namespace pilot
