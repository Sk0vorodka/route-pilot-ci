#include "replay/ReplayLayer.hpp"

#include "game/GameSession.hpp"
#include "game/RouteCursor.hpp"

namespace pilot {

bool ValidationCursor::reset(GameSession& session, SavedRoute const& route) {
    if (!m_cursor.prepare(route.actions, route.ticks)) return false;
    session.setSeed(route.seed);
    m_pathX.clear();
    m_pathY.clear();
    if (!session.reset()) {
        m_observation = {};
        m_observation.alive = false;
        return false;
    }
    m_observation = session.observe();
    m_pathX.push_back(m_observation.x);
    m_pathY.push_back(m_observation.y);
    return true;
}

ValidationCursor::Status ValidationCursor::status(Route const&) const {
    const bool atEnd = !m_cursor.mask();
    if (m_observation.complete && atEnd) return Status::Complete;
    if (m_observation.complete || !m_observation.alive || atEnd) return Status::Mismatch;
    return Status::Running;
}

ValidationCursor::Status ValidationCursor::step(GameSession& session, Route const& actions) {
    auto current = status(actions);
    if (current != Status::Running) return current;
    auto mask = m_cursor.mask();
    if (!mask) return Status::Mismatch;
    m_observation = session.step(*mask);
    m_cursor.consume();
    m_pathX.push_back(m_observation.x);
    m_pathY.push_back(m_observation.y);
    return status(actions);
}

} // namespace pilot
