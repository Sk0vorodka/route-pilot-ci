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
    return true;
}

/// Native autoplay runs the real level with Globed active, which is not
/// supported yet.
inline bool autoplayAvailable() {
    return automationAllowed(globedLoaded());
}

inline constexpr char GlobedUnavailableMessage[] =
    "Native autoplay is unavailable while Globed is loaded. Search and Self Test work with it. "
    "For autoplay, disable Globed in Geode and restart the game. Disconnecting is not enough.";

} // namespace pilot
