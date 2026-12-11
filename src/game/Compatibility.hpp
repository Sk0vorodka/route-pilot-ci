#pragma once

#include "AutomationPolicy.hpp"
#include <Geode/loader/Loader.hpp>

namespace pilot {

inline bool globedLoaded() {
    // Use only Geode's public loaded-mod state, independent of Globed's
    // connection state or private ABI. Disabling it takes a game restart.
    return geode::Loader::get()->isModLoaded("dankmeme.globed2");
}

inline bool automationAvailable() {
    return automationAllowed(globedLoaded());
}

inline constexpr char GlobedUnavailableMessage[] =
    "Route Pilot search, Self Test and autoplay are unavailable while Globed is loaded. "
    "For offline use, disable Globed in Geode and restart the game. "
    "Disconnecting is not enough.";

} // namespace pilot
