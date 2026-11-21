#include "ui/SolverPopup.hpp"
#include "game/GameSession.hpp"

#include <Geode/Enums.hpp>
#include <Geode/Geode.hpp>
#include <Geode/binding/ButtonSprite.hpp>
#include <Geode/binding/CCMenuItemSpriteExtra.hpp>
#include <Geode/binding/FLAlertLayer.hpp>
#include <Geode/modify/LevelInfoLayer.hpp>
#include <Geode/ui/BasedButtonSprite.hpp>

using namespace geode::prelude;

class $modify(RoutePilotLevelInfo, LevelInfoLayer) {
    struct Fields {
        bool cursorGuardScheduled = false;
    };

    bool init(GJGameLevel* level, bool challenge) {
        if (!LevelInfoLayer::init(level, challenge)) return false;
        if (!level || challenge) return true;
        auto type = level->m_levelType;
        if (type != GJLevelType::Saved && type != GJLevelType::SearchResult) return true;

        this->addAutoSolveEntry();
        return true;
    }

    void onEnterTransitionDidFinish() override {
        LevelInfoLayer::onEnterTransitionDidFinish();
        if (!m_level || m_level->m_levelString.empty()) return;
        pilot::setSessionHost(this);
        // Build the hidden simulation while the page is idle. Loading or
        // tearing it down inside a click is what froze the game. The delay
        // lets the enter transition finish first.
        this->scheduleOnce(schedule_selector(RoutePilotLevelInfo::precreateSession), 0.4f);
        // GD keeps re-hiding the OS cursor along unhookable inlined paths of
        // the hidden level, so counter it on every frame of the page.
        if (!m_fields->cursorGuardScheduled) {
            m_fields->cursorGuardScheduled = true;
            this->schedule(schedule_selector(RoutePilotLevelInfo::cursorGuard), 0.f);
        }
    }

    void onExit() override {
        pilot::releaseSession();
        pilot::setSessionHost(nullptr);
        this->unschedule(schedule_selector(RoutePilotLevelInfo::cursorGuard));
        m_fields->cursorGuardScheduled = false;
        pilot::restoreMenuAudio();
        LevelInfoLayer::onExit();
    }

    void precreateSession(float) {
        if (!m_level || m_level->m_levelString.empty()) return;
        if (auto session = pilot::acquireSession(m_level)) {
            // Re-entering the page (for example after closing a replay) runs
            // the hidden layer's onEnter cascade again: re-quiesce it and
            // bring the cursor and menu music back.
            session->quiesce();
            pilot::restoreMenuAudio();
        }
    }

    void cursorGuard(float) {
        pilot::ensureMenuAudio();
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
