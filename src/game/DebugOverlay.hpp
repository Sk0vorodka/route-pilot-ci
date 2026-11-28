#pragma once

#include <Geode/Geode.hpp>
#include <Geode/binding/PlayLayer.hpp>

namespace pilot {

// Optional debug overlay drawn in level coordinates during native autoplay:
// the studied trajectory (green), the expected position (yellow) and native
// hazard hitboxes near the player (red). Pure visualization, no physics.
class DebugOverlay final : public cocos2d::CCDrawNode {
public:
    // The route vectors must outlive the overlay (the autopilot owns them).
    static DebugOverlay* attach(PlayLayer* layer,
        std::vector<double> const& pathX, std::vector<double> const& pathY);
    void detach();
    void setTick(std::size_t tick) { m_tick = tick; }

protected:
    void update(float dt) override;

private:
    bool init(PlayLayer* layer);
    void redraw();

    PlayLayer* m_layer = nullptr;
    std::vector<double> const* m_pathX = nullptr;
    std::vector<double> const* m_pathY = nullptr;
    std::size_t m_tick = 0;
    float m_hazardTimer = 0.f;
    std::vector<cocos2d::CCRect> m_hazards;
};

} // namespace pilot
