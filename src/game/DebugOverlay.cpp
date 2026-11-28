#include "DebugOverlay.hpp"

#include <Geode/Enums.hpp>

using namespace geode::prelude;

namespace pilot {
namespace {
constexpr ccColor4F RouteColor{0.1f, 0.95f, 0.25f, 0.85f};
constexpr ccColor4F ExpectedColor{1.f, 0.85f, 0.1f, 0.95f};
constexpr ccColor4F HazardColor{1.f, 0.15f, 0.15f, 0.8f};

void rectOutline(CCDrawNode* node, CCRect const& rect, ccColor4F const& color) {
    const float x0 = rect.origin.x;
    const float y0 = rect.origin.y;
    const float x1 = x0 + rect.size.width;
    const float y1 = y0 + rect.size.height;
    node->drawSegment({x0, y0}, {x1, y0}, 1.2f, color);
    node->drawSegment({x1, y0}, {x1, y1}, 1.2f, color);
    node->drawSegment({x1, y1}, {x0, y1}, 1.2f, color);
    node->drawSegment({x0, y1}, {x0, y0}, 1.2f, color);
}
} // namespace

DebugOverlay* DebugOverlay::attach(PlayLayer* layer,
    std::vector<double> const& pathX, std::vector<double> const& pathY) {
    if (!layer || !layer->m_objectLayer) return nullptr;
    auto node = new DebugOverlay;
    node->m_pathX = &pathX;
    node->m_pathY = &pathY;
    if (!node->init(layer)) {
        delete node;
        return nullptr;
    }
    node->autorelease();
    layer->m_objectLayer->addChild(node, 1000);
    node->scheduleUpdate();
    return node;
}

bool DebugOverlay::init(PlayLayer* layer) {
    if (!CCDrawNode::init()) return false;
    m_layer = layer;
    return true;
}

void DebugOverlay::detach() {
    unscheduleUpdate();
    if (getParent()) removeFromParentAndCleanup(true);
}

void DebugOverlay::update(float dt) {
    m_hazardTimer -= dt;
    redraw();
}

void DebugOverlay::redraw() {
    clear();
    if (!m_layer || !m_layer->m_player1) return;
    const float px = m_layer->m_player1->getPositionX();
    const float py = m_layer->m_player1->getPositionY();

    // Native hazard hitboxes, refreshed at 4 Hz inside a bounded window.
    if (m_hazardTimer <= 0.f) {
        m_hazardTimer = 0.25f;
        m_hazards.clear();
        if (m_layer->m_objects) {
            for (auto object : CCArrayExt<GameObject*>(m_layer->m_objects)) {
                if (object->m_objectType != GameObjectType::Hazard) continue;
                const auto ox = object->getPositionX();
                if (ox < px - 100.f || ox > px + 900.f) continue;
                m_hazards.push_back(object->getObjectRect());
            }
        }
    }
    for (auto const& rect : m_hazards) rectOutline(this, rect, HazardColor);

    // The studied route, a bounded window around the current route tick.
    if (m_pathX && m_pathY) {
        const auto count = std::min(m_pathX->size(), m_pathY->size());
        const auto begin = m_tick > 120 ? m_tick - 120 : std::size_t{0};
        const auto end = std::min(count, m_tick + 1200);
        for (auto i = begin; i + 1 < end; ++i) {
            CCPoint a{static_cast<float>((*m_pathX)[i]), static_cast<float>((*m_pathY)[i])};
            CCPoint b{static_cast<float>((*m_pathX)[i + 1]), static_cast<float>((*m_pathY)[i + 1])};
            drawSegment(a, b, 1.5f, RouteColor);
        }
        if (m_tick < count) {
            drawDot({static_cast<float>((*m_pathX)[m_tick]),
                static_cast<float>((*m_pathY)[m_tick])}, 5.f, ExpectedColor);
        }
    }
    drawDot({px, py}, 4.f, {1.f, 1.f, 1.f, 0.9f});
}

} // namespace pilot
