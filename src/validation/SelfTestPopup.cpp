#include "SelfTestPopup.hpp"

#include "game/GameSession.hpp"
#include "game/Compatibility.hpp"
#include "replay/RouteStore.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/ButtonSprite.hpp>
#include <Geode/binding/CCMenuItemSpriteExtra.hpp>

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <sstream>

using namespace geode::prelude;

namespace pilot {
namespace {
constexpr float PopupWidth = 340.f;
constexpr float PopupHeight = 216.f;
constexpr float Center = PopupWidth / 2.f;

CCLabelBMFont* addLabel(CCNode* parent, char const* text, CCPoint position, float scale,
                        ccColor3B color = {255, 255, 255}, char const* font = "bigFont.fnt") {
    auto label = CCLabelBMFont::create(text, font);
    label->setPosition(position);
    label->setScale(scale);
    label->setColor(color);
    parent->addChild(label, 1);
    return label;
}

std::string jsonEscape(std::string const& text) {
    std::string result;
    for (char ch : text) {
        if (ch == '\\' || ch == '"') result.push_back('\\');
        if (ch != '\n' && ch != '\r') result.push_back(ch);
    }
    return result;
}

bool active(SearchStatus status) {
    return status == SearchStatus::Running || status == SearchStatus::Validating;
}
} // namespace

SelfTestPopup* SelfTestPopup::create() {
    auto popup = new SelfTestPopup;
    if (popup->init()) {
        popup->autorelease();
        return popup;
    }
    delete popup;
    return nullptr;
}

bool SelfTestPopup::init() {
    if (!automationAvailable() || !sessionHost()) return false;
    if (!Popup::init(PopupWidth, PopupHeight)) return false;
    setTitle("Route Pilot Self Test");
    setID("route-pilot-self-test");
    m_phaseLabel = addLabel(m_mainLayer, "Preparing", {Center, 155.f}, .65f, {110, 233, 255});
    m_detailLabel = addLabel(m_mainLayer, "", {Center, 130.f}, .72f, {213, 224, 239}, "chatFont.fnt");
    m_progressLabel = addLabel(m_mainLayer, "0 / 0", {Center, 92.f}, .65f, {255, 255, 255}, "chatFont.fnt");
    auto sprite = ButtonSprite::create("Close", 84, 0, .54f, true, "bigFont.fnt", "GJ_button_06.png", 32.f);
    auto button = CCMenuItemSpriteExtra::create(sprite, this, menu_selector(SelfTestPopup::onClose));
    button->setPosition({Center, 26.f});
    m_buttonMenu->addChild(button);

    const auto reportDir = std::filesystem::path(Mod::get()->getSaveDir().native());
    // Geode does not create the per-mod save directory by itself.
    std::error_code directoryError;
    std::filesystem::create_directories(reportDir, directoryError);
    auto reportPath = reportDir / "native-validation.jsonl";
    m_report.open(reportPath, std::ios::binary | std::ios::trunc);
    if (!m_report) return false;
    m_report << "{\"type\":\"metadata\",\"gd\":\"2.2091\",\"geode\":\"6.0.0\",\"format\":\"native-validation-v1\"}\n";
    m_report.flush();
    m_warmupFrames = 3;
    scheduleUpdate();
    return true;
}

void SelfTestPopup::startCase() {
    if (m_index >= nativeCases().size()) {
        finishReport();
        return;
    }
    m_case = &nativeCases()[m_index];
    m_level = GJGameLevel::create();
    m_level->m_levelString = m_case->levelString;
    m_level->m_levelName = m_case->name;
    m_level->m_levelID = 0;
    m_level->m_levelVersion = 1;
    m_level->m_gameVersion = 22;
    m_level->m_audioTrack = 0;
    m_level->m_songID = 0;
    m_level->m_twoPlayerMode = m_case->twoPlayer;
    m_session = acquireSession(m_level);
    if (!m_session) {
        finishCase(false, "Could not create the hidden simulation");
        return;
    }
    m_actualMode = -1;
    m_deadline = Clock::now() + std::chrono::milliseconds(m_case->maxWallMs);
    m_phaseLabel->setString(m_case->name.c_str());
    m_detailLabel->setString("Loading native PlayLayer");
    m_progressLabel->setString(fmt::format("{} / {}  passed {}  failed {}", m_index + 1,
        nativeCases().size(), m_passed, m_failed).c_str());
    m_stage = Stage::Loading;
}

void SelfTestPopup::update(float) {
    Ref<SelfTestPopup> keepAlive(this);
    if (m_stage == Stage::Closing || m_stage == Stage::Finished) return;
    if (m_warmupFrames > 0) {
        --m_warmupFrames;
        return;
    }
    if (m_stage == Stage::CaseDone) {
        startCase();
        return;
    }
    if (Clock::now() >= m_deadline) {
        // Exhausting the budget is a valid outcome for an intentional negative
        // case. It proves no route was reported, not a validation failure.
        finishCase(!m_case->expectSolution, "Case time limit expired");
        return;
    }
    try {
        if (m_stage == Stage::Loading) {
            m_session->pumpLoading();
            if (!m_session->ready()) return;
            m_actualMode = m_session->observe().mode;
            if (m_case->expectedMode >= 0 && m_actualMode != m_case->expectedMode) {
                finishCase(false, fmt::format("Unexpected mode {}, expected {}", m_actualMode, m_case->expectedMode));
                return;
            }
            SearchSettings settings;
            settings.prefixReplay = true;
            settings.repairWarmStart = true;
            settings.hillClimb = true;
            settings.platformer = m_session->layer()->m_isPlatformer;
            settings.twoPlayer = m_level->m_twoPlayerMode;
            settings.maxSnapshots = 256;
            settings.beamWidth = 16;
            settings.maxWallTime = std::chrono::milliseconds(m_case->maxWallMs);
            settings.maxSimTicks = m_case->maxSimTicks;
            settings.maxRunTicks = m_case->maxRunTicks;
            m_session->setSeed(0x7152719u);
            m_search = std::make_unique<Search>(*m_session, std::move(settings));
            m_stage = Stage::Searching;
            m_detailLabel->setString("Searching a route");
            return;
        }
        const auto burstEnd = std::min(m_deadline, Clock::now() + m_workSlice);
        if (m_stage == Stage::Searching) {
            while (m_search && active(m_search->status()) && Clock::now() < burstEnd) {
                m_search->pump(m_workSlice);
            }
            m_status = m_search->status();
            if (active(m_status)) return;
            if (m_status == SearchStatus::Solved) {
                SavedRoute route;
                route.actions = m_search->solution();
                route.seed = m_session->seed();
                route.fingerprint = levelFingerprint(m_level);
                for (auto const& action : route.actions) route.ticks += action.ticks;
                if (!m_cursor.reset(*m_session, route)) {
                    finishCase(false, "Could not reset for independent replay");
                    return;
                }
                m_stage = Stage::Replaying;
                m_detailLabel->setString("Independent replay from the start");
                return;
            }
            finishCase(!m_case->expectSolution &&
                (m_status == SearchStatus::Exhausted || m_status == SearchStatus::BudgetExceeded),
                m_case->expectSolution ? "Search did not find a route" : "Negative case accepted");
            return;
        }
        if (m_stage == Stage::Replaying) {
            auto status = m_cursor.status(m_search->solution());
            while (status == ValidationCursor::Status::Running && Clock::now() < burstEnd) {
                status = m_cursor.step(*m_session, m_search->solution());
            }
            if (status == ValidationCursor::Status::Running) return;
            finishCase(m_case->expectSolution && status == ValidationCursor::Status::Complete,
                status == ValidationCursor::Status::Complete ? "Solve and replay passed" : "Replay diverged");
        }
    } catch (std::exception const& error) {
        finishCase(false, error.what());
    } catch (...) {
        finishCase(false, "Unexpected native error");
    }
}

void SelfTestPopup::finishCase(bool passed, std::string const& detail) {
    if (m_stage == Stage::Closing || m_stage == Stage::Finished) return;
    if (passed) ++m_passed;
    else ++m_failed;
    if (m_report) {
        m_report << "{\"type\":\"case\",\"name\":\"" << jsonEscape(m_case->name)
                 << "\",\"expectedMode\":" << m_case->expectedMode
                 << ",\"actualMode\":" << m_actualMode
                 << ",\"passed\":" << (passed ? "true" : "false")
                 << ",\"status\":\"" << jsonEscape(detail) << "\"";
        if (m_search) {
            m_report << ",\"explored\":" << m_search->stats().explored
                     << ",\"simulatedTicks\":" << m_search->stats().simulatedTicks
                     << ",\"repairBestTick\":" << m_search->stats().repairBestTick;
        }
        m_report << "}\n";
        m_report.flush();
    }
    log::info("Route Pilot self-test case {}: {} — {}", m_case->name, passed ? "PASS" : "FAIL", detail);
    m_search.reset();
    pilot::releaseSessionDeferred(std::move(m_session));
    ++m_index;
    m_case = nullptr;
    m_stage = Stage::CaseDone;
    m_warmupFrames = 2;
}

void SelfTestPopup::finishReport() {
    m_stage = Stage::Finished;
    m_phaseLabel->setString("Self test finished");
    m_detailLabel->setString(fmt::format("Passed: {}  Failed: {}", m_passed, m_failed).c_str());
    m_progressLabel->setString("native-validation.jsonl");
    if (m_report) {
        m_report << "{\"type\":\"summary\",\"passed\":" << m_passed
                 << ",\"failed\":" << m_failed << "}\n";
        m_report.flush();
    }
    closeReport();
}

void SelfTestPopup::closeReport() {
    if (m_report) m_report.close();
}

void SelfTestPopup::onClose(CCObject* sender) {
    if (m_stage == Stage::Closing) return;
    m_stage = Stage::Closing;
    m_search.reset();
    pilot::releaseSessionDeferred(std::move(m_session));
    closeReport();
    Popup::onClose(sender);
}

void SelfTestPopup::onExit() {
    m_search.reset();
    pilot::releaseSessionDeferred(std::move(m_session));
    closeReport();
    Popup::onExit();
}

} // namespace pilot
