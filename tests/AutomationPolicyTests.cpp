#include "game/AutomationPolicy.hpp"

#include <iostream>
#include <stdexcept>

namespace {
void check(bool value, char const* message) {
    if (!value) throw std::runtime_error(message);
}
}

int main() {
    using namespace pilot;
    try {
        NativeLaunchRequest request;
        bool prepared = true;
        int manualPlays = 0;
        int autoplayClaims = 0;
        auto nativeInit = [&](bool globedLoaded) {
            if (prepared && request.mayClaim(globedLoaded)) {
                prepared = false;
                ++autoplayClaims;
            } else {
                ++manualPlays;
            }
        };
        auto ordinaryPlay = [&](bool globedLoaded) {
            request.onPlay();
            nativeInit(globedLoaded);
        };

        // A verified route must not turn the level page's ordinary Play into
        // autoplay, including when Globed is present and disconnected.
        ordinaryPlay(false);
        ordinaryPlay(true);
        check(prepared && manualPlays == 2 && autoplayClaims == 0,
            "ordinary Play remains manual with a prepared route");

        check(automationAllowed(false), "offline automation available without Globed");
        check(!automationAllowed(true), "loaded Globed blocks automation");
        check(!request.run(true, [&] { ordinaryPlay(true); return true; }),
            "Globed blocks explicit autoplay before the native launch callback");
        check(prepared && manualPlays == 2 && autoplayClaims == 0,
            "a blocked request has no native launch side effects");

        check(request.run(false, [&] {
            request.onPlay();
            check(request.pending(), "explicit onPlay keeps its queued request");
            check(!request.mayClaim(false), "onPlay alone does not authorize a claim");
            check(!request.run(false, [] { return true; }),
                "nested explicit launches are rejected");
            return true;
        }), "an explicit offline request queues native loading");
        check(request.pending() && !request.mayClaim(false),
            "request survives native action delay without authorizing unrelated init");
        check(prepared && autoplayClaims == 0, "queued loading does not claim early");
        check(request.claimDuring(false, [&] {
            check(!request.mayClaim(true), "Globed also blocks a claim in the creation step");
            check(!request.claimDuring(false, [] {}), "nested creation scopes are rejected");
            nativeInit(false);
            nativeInit(false);
        }), "the queued native creation gets the explicit claim scope");
        check(!prepared && autoplayClaims == 1 && manualPlays == 3,
            "only the explicit launch claims the prepared route");
        check(!request.pending() && !request.mayClaim(false),
            "native creation consumes the request and revokes claim access");
        check(!request.claimDuring(false, [] {}), "creation request is one shot");

        prepared = true;
        check(request.run(false, [] { return true; }), "queue another explicit request");
        ordinaryPlay(false);
        check(prepared && autoplayClaims == 1 && !request.pending(),
            "ordinary Play cancels a pending explicit request without autoplay");
        check(!request.claimDuring(false, [] {}), "cancelled delayed step cannot claim");

        check(!request.run(false, [] { return false; }), "native launch can decline");
        check(!request.mayClaim(false), "declined launch revokes authorization");
        check(!request.claimDuring(false, [] {}), "failed request cannot authorize a delayed step");
        ordinaryPlay(false);
        check(prepared && autoplayClaims == 1,
            "a deferred native callback cannot claim a failed launch later");

        bool exceptionSeen = false;
        try {
            request.run(false, []() -> bool { throw std::runtime_error("native launch failed"); });
        } catch (std::runtime_error const&) {
            exceptionSeen = true;
            check(!request.pending(), "exception cancels the launch request");
        }
        check(exceptionSeen, "launch exception must propagate");
        check(request.run(false, [] { return true; }), "launch gate can be reused after an exception");
        try {
            request.claimDuring(false, [] { throw std::runtime_error("creation failed"); });
        } catch (std::runtime_error const&) {
            check(!request.pending() && !request.mayClaim(false), "creation exception revokes authorization");
        }
        check(!request.claimDuring(false, [] {}), "creation failure cannot arm later manual Play");

        check(request.run(false, [] { return true; }), "queue before Globed check at creation");
        check(!request.claimDuring(true, [] { throw std::runtime_error("blocked callback ran"); }),
            "loaded Globed blocks the native creation claim callback");
        check(!request.pending() && !request.mayClaim(false), "blocked creation consumes stale request");
        check(request.run(false, [] { return true; }), "queue before page exit");
        request.cancel();
        check(!request.claimDuring(false, [] {}), "page exit cancels queued authorization");
        std::cout << "Automation compatibility/native launch tests passed\n";
    } catch (std::exception const& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
