#pragma once

#include "AutomationPolicy.hpp"
#include <Geode/loader/Loader.hpp>

namespace pilot {

inline bool globedLoaded() {
    // Use only Geode's public loaded-mod state, independent of Globed's
    // connection state or private ABI. Disabling it takes a game restart.
    return geode::Loader::get()->isModLoaded("dankmeme.globed2");
}

/// Search and Self Test work with Globed loaded: its hooks are suspended while
/// the hidden simulation exists (see HookSuspension).
inline bool automationAvailable() {
    return automationAllowed(globedLoaded());
}

/// Native autoplay plays the real level, so Globed sees it like ordinary play
/// and the other players see the player.
inline bool autoplayAvailable() {
    return automationAllowed(globedLoaded());
}

inline constexpr char GlobedUnavailableMessage[] =
    "Route Pilot automation is unavailable while Globed is loaded.";

} // namespace pilot
