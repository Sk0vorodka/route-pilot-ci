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

private:
    RouteCursor m_cursor;
    Observation m_observation;
};

} // namespace pilot
