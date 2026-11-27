#pragma once

#include "game/RouteCursor.hpp"
#include "replay/RouteStore.hpp"

namespace pilot {

class GameSession;

// Cache verification uses the same normal-mode adapter as search.
class ValidationCursor {
public:
    enum class Status { Running, Complete, Mismatch };

    bool reset(GameSession& session, SavedRoute const& route);
    Status status(Route const& actions) const;
    Status step(GameSession& session, Route const& actions);
    Observation const& observation() const { return m_observation; }
    // Player position observed at each route tick, index == tick. Used by the
    // autopilot to locate the first divergence between study and real play.
    std::vector<double> const& pathX() const { return m_pathX; }
    std::vector<double> const& pathY() const { return m_pathY; }

private:
    RouteCursor m_cursor;
    Observation m_observation;
    std::vector<double> m_pathX;
    std::vector<double> m_pathY;
};

} // namespace pilot
