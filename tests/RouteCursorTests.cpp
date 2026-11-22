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

        // Native update boundaries: one injection per update, even with
        // multiple substeps — the closing substep is not a new update.
        PhysicsTickGate gate;
        check(gate.shouldInject(), "first substep injects");
        gate.markInjected();
        gate.endCall(true);
        check(gate.shouldInject(), "next single-substep update injects");
        gate.markInjected();
        gate.endCall(true);
        // Two-substep update: first injects, second must NOT be a new update.
        check(gate.shouldInject(), "multi-substep update injects at its first substep");
        gate.markInjected();
        gate.endCall(false);
        check(!gate.shouldInject(), "second substep of the same update is not a new tick");
        gate.endCall(true);
        check(gate.shouldInject(), "update after the closing substep injects");
        gate.markInjected();
        gate.endCall(true);
        // The exact regression: last=false then last=true must not double-fire.
        gate.reset();
        check(gate.shouldInject(), "regression: first substep");
        gate.markInjected();
        gate.endCall(false);
        check(!gate.shouldInject(), "regression: closing substep does not inject again");
        gate.endCall(true);
        check(!isLogicalPhysicsTick(0, false, true), "zero delta does not count");
        check(!isLogicalPhysicsTick(-1, false, false), "negative delta does not count");
        check(!isLogicalPhysicsTick(std::numeric_limits<float>::quiet_NaN(), false, false), "nonfinite delta rejected");
        std::cout << "Route cursor/native boundary tests passed\n";
    } catch (std::exception const& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
