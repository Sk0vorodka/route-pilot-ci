#pragma once

#include "NativeCases.hpp"
#include "replay/ReplayLayer.hpp"

#include <Geode/ui/Popup.hpp>

#include <chrono>
#include <fstream>
#include <memory>
#include <string>

namespace pilot {

class SelfTestPopup final : public geode::Popup {
public:
    static SelfTestPopup* create();

private:
    using Clock = std::chrono::steady_clock;
    enum class Stage { Loading, Searching, Replaying, CaseDone, Finished, Closing };

    bool init();
    void update(float dt) override;
    void onClose(cocos2d::CCObject* sender) override;
    void onExit() override;

    void startCase();
    void finishCase(bool passed, std::string const& detail);
    void finishReport();
    void closeReport();

    std::shared_ptr<GameSession> m_session;
    geode::Ref<GJGameLevel> m_level;
    std::unique_ptr<Search> m_search;
    ValidationCursor m_cursor;
    NativeCase const* m_case = nullptr;
    Stage m_stage = Stage::CaseDone;
    SearchStatus m_status = SearchStatus::Running;
    Clock::time_point m_deadline{};
    std::chrono::milliseconds m_workSlice{8};
    std::size_t m_index = 0;
    std::size_t m_passed = 0;
    std::size_t m_failed = 0;
    int m_actualMode = -1;
    int m_warmupFrames = 0;
    std::ofstream m_report;

    cocos2d::CCLabelBMFont* m_phaseLabel = nullptr;
    cocos2d::CCLabelBMFont* m_detailLabel = nullptr;
    cocos2d::CCLabelBMFont* m_progressLabel = nullptr;
};

} // namespace pilot
