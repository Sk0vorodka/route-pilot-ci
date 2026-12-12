#pragma once

#include <utility>

namespace pilot {

/// Globed no longer blocks automation: its hooks are suspended while the
/// hidden simulation runs, and native autoplay plays the real level where
/// Globed is meant to see the player. Kept as the single policy point in case
/// a combination turns out to be unsafe again.
constexpr bool automationAllowed(bool /*globedLoaded*/) noexcept {
    return true;
}

// Native onPlay queues the actual scene creation for a later playStep3.
// Carry an explicit request across that delay, but authorize claims only
// inside that creation step. A manual Play cancels any pending request.
class NativeLaunchRequest {
    bool m_starting = false;
    bool m_pending = false;
    bool m_creating = false;

public:
    void cancel() noexcept { m_pending = false; }
    bool pending() const noexcept { return m_pending; }
    void onPlay() noexcept {
        if (!m_starting) cancel();
    }

    bool mayClaim(bool globedLoaded) const noexcept {
        return m_creating && automationAllowed(globedLoaded);
    }

    template <class Launch>
    bool run(bool globedLoaded, Launch&& launch) {
        if (m_starting || m_pending || m_creating || !automationAllowed(globedLoaded)) return false;
        m_starting = true;
        m_pending = true;
        bool accepted = false;
        struct Reset {
            NativeLaunchRequest& request;
            bool& accepted;
            ~Reset() {
                request.m_starting = false;
                if (!accepted) request.cancel();
            }
        } reset{*this, accepted};
        accepted = std::forward<Launch>(launch)();
        return accepted;
    }

    template <class Create>
    bool claimDuring(bool globedLoaded, Create&& create) {
        if (m_creating) return false;
        if (!std::exchange(m_pending, false) || !automationAllowed(globedLoaded)) return false;
        m_creating = true;
        struct Reset {
            bool& creating;
            ~Reset() { creating = false; }
        } reset{m_creating};
        std::forward<Create>(create)();
        return true;
    }
};

} // namespace pilot
