#include "ui/SolverPopup.hpp"
#include "game/GameSession.hpp"
#include "game/Autopilot.hpp"

#include <Geode/Enums.hpp>
#include <Geode/Geode.hpp>
#include <Geode/binding/ButtonSprite.hpp>
#include <Geode/binding/CCMenuItemSpriteExtra.hpp>
#include <Geode/binding/FLAlertLayer.hpp>
#include <Geode/modify/LevelInfoLayer.hpp>
#include <Geode/modify/CCDirector.hpp>
#include <Geode/ui/BasedButtonSprite.hpp>

using namespace geode::prelude;

namespace {
bool pilotStopped = false;
void shutdownPilot() {
    if (pilotStopped) return;
    pilotStopped = true;
    pilot::shutdownSessions();
    pilot::shutdownAutopilot();
}

void resetPilotShutdown() {
    pilotStopped = false;
    pilot::resetShutdown();
}
}

class $modify(RoutePilotDirector, CCDirector) {
    void end() {
        shutdownPilot();
        CCDirector::end();
    }

    void purgeDirector() {
        shutdownPilot();
        CCDirector::purgeDirector();
    }
};

class $modify(RoutePilotLevelInfo, LevelInfoLayer) {
    bool init(GJGameLevel* level, bool challenge) {
        resetPilotShutdown();
        if (!LevelInfoLayer::init(level, challenge)) return false;
        if (!level || challenge) return true;
        auto type = level->m_levelType;
        if (type != GJLevelType::Saved && type != GJLevelType::SearchResult) return true;

        this->addAutoSolveEntry();
        return true;
    }

    void onEnterTransitionDidFinish() override {
        LevelInfoLayer::onEnterTransitionDidFinish();
        pilot::registerAutopilotPage(this);
        pilot::setSessionHost(this);
        if (!m_level || m_level->m_levelString.empty()) return;
        // Build the hidden simulation while the page is idle. Loading or
        // tearing it down inside a click is what froze the game. The delay
        // lets the enter transition finish first.
        this->scheduleOnce(schedule_selector(RoutePilotLevelInfo::precreateSession), 0.4f);
    }

    void onExit() override {
        this->unschedule(schedule_selector(RoutePilotLevelInfo::precreateSession));
        if (pilot::isSessionHost(this)) {
            pilot::releaseSessionDeferred();
            pilot::clearSessionHost(this);
            pilot::restoreMenuAudio();
        }
        pilot::clearAutopilotPage(this);
        LevelInfoLayer::onExit();
    }

    void onPlay(CCObject* sender) {
        this->unschedule(schedule_selector(RoutePilotLevelInfo::precreateSession));
        pilot::prepareNativePlay(this);
        if (pilot::isSessionHost(this)) pilot::releaseSession();
        LevelInfoLayer::onPlay(sender);
    }

    void precreateSession(float) {
        if (!pilot::isSessionHost(this) || !m_level || m_level->m_levelString.empty()) return;
        if (auto session = pilot::acquireSession(m_level)) {
            session->quiesce();
            pilot::restoreMenuAudio();
        }
    }

    void addAutoSolveEntry() {
        auto const fallback = [this]() { this->addTextEntry(); };
        if (!m_playBtnMenu || !m_playSprite) return fallback();
        auto playButton = m_playSprite->getParent();
        if (!playButton) return fallback();
        // The auto difficulty face: GD players already read it as "a level
        // that plays itself".
        auto icon = CircleButtonSprite::createWithSpriteFrameName(
            "difficulty_auto_btn_001.png", .52f, CircleBaseColor::Blue, CircleBaseSize::Medium);
        if (!icon) return fallback();
        auto button = CCMenuItemSpriteExtra::create(icon, this, menu_selector(RoutePilotLevelInfo::onAutoSolve));
        if (!button) return fallback();
        button->setID("route-pilot-auto-solve");
        auto const pos = playButton->getPosition();
        auto const size = playButton->getScaledContentSize();
        button->setPosition({pos.x + size.width / 2.f + 28.f, pos.y});
        m_playBtnMenu->addChild(button);
    }

    void addTextEntry() {
        auto sprite = ButtonSprite::create(
            "Auto Solve", 92, 0, .55f, true, "bigFont.fnt", "GJ_button_02.png", 30.f
        );
        if (!sprite) return;
        auto button = CCMenuItemSpriteExtra::create(
            sprite, this, menu_selector(RoutePilotLevelInfo::onAutoSolve)
        );
        auto menu = CCMenu::create();
        if (!button || !menu) return;

        button->setID("route-pilot-auto-solve");
        button->setPosition({0.f, 0.f});
        menu->setID("route-pilot-entry-menu");
        auto size = CCDirector::get()->getWinSize();
        menu->setPosition({size.width - 85.f, 25.f});
        menu->addChild(button);
        this->addChild(menu, 10);
    }

    void onAutoSolve(CCObject*) {
        // The LevelInfoLayer may replace its level when a download finishes.
        if (!m_level || m_level->m_levelString.empty()) {
            FLAlertLayer::create(
                "Route Pilot",
                "Download the level normally, then return and choose Auto Solve.",
                "OK"
            )->show();
            return;
        }
        if (m_isBusy) return;
        if (auto popup = pilot::SolverPopup::create(m_level)) {
            popup->show();
        } else {
            FLAlertLayer::create("Route Pilot", "Could not open Auto Solve.", "OK")->show();
        }
    }
};
