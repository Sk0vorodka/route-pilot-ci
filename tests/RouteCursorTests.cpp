#include "game/RouteCursor.hpp"
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
void check(bool value, char const* message) {
    if (!value) throw std::runtime_error(message);
}
}

int main() {
    using namespace pilot;
    try {
        RouteCursor cursor;
        check(cursor.prepare({{1, 1}, {0, 2}, {8, 1}}, 4), "prepare valid route");
        for (auto expected : {1, 0, 0, 8}) {
            check(cursor.mask() && *cursor.mask() == expected, "exact edge mask");
            check(cursor.consume(), "consume once");
        }
        check(cursor.tick() == 4 && !cursor.mask() && !cursor.consume(), "terminal boundary");
        cursor.rewind();
        check(cursor.tick() == 0 && cursor.mask() == 1, "full restart rewind");
        check(!cursor.prepare({}, 0), "empty route rejected");
        check(!cursor.prepare({{1, 0}}, 0), "zero duration rejected");
        check(!cursor.prepare({{6, 1}}, 1), "contradictory player1 movement rejected");
        check(!cursor.prepare({{48, 1}}, 1), "contradictory player2 movement rejected");
        check(!cursor.prepare({{64, 1}}, 1), "unknown button rejected");
        check(!cursor.prepare({{0, 2}}, 1), "duration mismatch rejected");
        check(!cursor.prepare({{0, static_cast<unsigned>(RouteCursor::MaxTicks)}, {0, 1}}, RouteCursor::MaxTicks + 1), "bounded duration");
        check(isCompatiblePhysicsTick(1.f / 240.f, false, false), "recorded seconds boundary accepted");
        check(isCompatiblePhysicsTick(0.004166667f, false, true), "native log delta accepted");
        check(isCompatiblePhysicsTick(1.f / 480.f, true, false), "CBF half-step delta accepted");
        check(!isCompatiblePhysicsTick(1.f / 480.f, false, true), "half delta is not a full step");
        check(!isCompatiblePhysicsTick(.25f, false, true), "motion-normalized delta is not seconds");
        check(!isCompatiblePhysicsTick(1.f / 60.f, false, true), "display delta is not a physics tick");
        check(!isCompatiblePhysicsTick(0, true, true), "zero delta does not count");
        check(!isCompatiblePhysicsTick(-1, false, false), "negative delta does not count");
        check(!isCompatiblePhysicsTick(std::numeric_limits<float>::quiet_NaN(), true, false), "nonfinite delta rejected");
        check(isLogicalPhysicsTick(NativeTickSeconds, false, false), "nonfinal native substep counts");
        check(isLogicalPhysicsTick(NativeTickSeconds, false, true), "final native substep counts");
        check(!isLogicalPhysicsTick(NativeTickSeconds / 2.f, true, false), "CBF half step does not count");

        // One route tick per physics substep, not per update frame: a frame
        // with several substeps advances several route ticks.
        SubstepAccumulator acc;
        check(acc.shouldInject(false), "full substep injects");
        check(acc.advance(false) == 1, "full substep completes one tick");
        check(acc.shouldInject(false), "next full substep is a new tick");
        check(acc.advance(false) == 1, "another full tick");
        // Half pair: first half injects, second half completes the tick.
        check(acc.shouldInject(true), "first half substep injects");
        check(acc.advance(true) == 0, "first half does not complete a tick");
        check(!acc.shouldInject(true), "second half does not inject again");
        check(acc.advance(true) == 1, "second half completes the tick");
        check(acc.shouldInject(false), "full substep after a half pair");
        check(acc.advance(false) == 1, "full substep completes after halves");
        // A full boundary must not leave a stale half that suppresses the
        // next half-step's input and consumes a tick without injecting it.
        acc.reset();
        check(acc.shouldInject(true), "mixed sequence first half injects");
        check(acc.advance(true) == 0, "mixed sequence first half waits");
        check(acc.shouldInject(false), "mixed sequence full boundary injects");
        check(acc.advance(false) == 1, "mixed sequence full boundary completes");
        check(acc.shouldInject(true), "half after full starts a fresh pair");
        check(acc.advance(true) == 0, "fresh first half waits");
        check(!acc.shouldInject(true), "fresh second half reuses its mask");
        check(acc.advance(true) == 1, "fresh second half completes");
        // A 60 FPS frame has four full substeps: four route ticks.
        acc.reset();
        int ticks = 0;
        for (int i = 0; i < 4; ++i) {
            check(acc.shouldInject(false), "every substep in a 60 FPS frame injects");
            ticks += acc.advance(false);
        }
        check(ticks == 4, "four substeps complete four route ticks");
        check(!isLogicalPhysicsTick(0, false, true), "zero delta does not count");
        check(!isLogicalPhysicsTick(-1, false, false), "negative delta does not count");
        check(!isLogicalPhysicsTick(std::numeric_limits<float>::quiet_NaN(), false, false), "nonfinite delta rejected");
        std::cout << "Route cursor/native boundary tests passed\n";
    } catch (std::exception const& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
