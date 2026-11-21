#include "ui/SolverPopup.hpp"

#include <Geode/Enums.hpp>
#include <Geode/Geode.hpp>
#include <Geode/binding/ButtonSprite.hpp>
#include <Geode/binding/CCMenuItemSpriteExtra.hpp>
#include <Geode/binding/FLAlertLayer.hpp>
#include <Geode/modify/LevelInfoLayer.hpp>

using namespace geode::prelude;

class $modify(RoutePilotLevelInfo, LevelInfoLayer) {
    bool init(GJGameLevel* level, bool challenge) {
        if (!LevelInfoLayer::init(level, challenge)) return false;
        if (!level || challenge) return true;
        auto type = level->m_levelType;
        if (type != GJLevelType::Saved && type != GJLevelType::SearchResult) return true;

        auto sprite = ButtonSprite::create(
            "Auto Solve", 92, 0, .55f, true, "bigFont.fnt", "GJ_button_02.png", 30.f
        );
        if (!sprite) return true;
        auto button = CCMenuItemSpriteExtra::create(
            sprite, this, menu_selector(RoutePilotLevelInfo::onAutoSolve)
        );
        auto menu = CCMenu::create();
        if (!button || !menu) return true;

        button->setID("route-pilot-auto-solve");
        button->setPosition({0.f, 0.f});
        menu->setID("route-pilot-entry-menu");
        auto size = CCDirector::get()->getWinSize();
        menu->setPosition({size.width - 85.f, 25.f});
        menu->addChild(button);
        this->addChild(menu, 10);
        return true;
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
