#include "NativeCases.hpp"

namespace pilot {
namespace {
std::string settings(int mode, bool gravity = false, bool mini = false,
                     bool dual = false, bool independent = false, bool platformer = false) {
    std::string result = "kS1,40,kS2,62,kS3,255,kA1,0,kA2," + std::to_string(mode) + ",kA4,0";
    if (gravity) result += ",kA11,1";
    if (mini) result += ",kA3,1";
    if (dual) result += ",kA8,1";
    if (independent) result += ",kA10,1";
    if (platformer) result += ",kA22,1";
    return result + ";";
}

std::string object(int id, float x, float y, float rotation = 0) {
    auto result = "1," + std::to_string(id) + ",2," + std::to_string(x) + ",3," + std::to_string(y);
    if (rotation != 0) result += ",6," + std::to_string(rotation);
    return result + ";";
}

std::string course(std::string const& extra = {}) {
    return extra + object(1, 900, 105);
}

std::string wall() { return object(1, 300, 105) + object(1, 300, 135); }
std::string spikes() { return object(8, 450, 105) + object(8, 480, 105) + object(8, 510, 105); }
std::string shipCorridor() {
    return object(8, 300, 105) + object(8, 450, 285) + object(8, 600, 105) + object(8, 750, 285);
}

NativeCase make(std::string name, std::string level, int mode,
                bool platformer = false, bool twoPlayer = false) {
    return {std::move(name), std::move(level), mode, platformer, twoPlayer, true, 3000, 300000, 15000};
}
} // namespace

std::vector<NativeCase> const& nativeCases() {
    static const std::vector<NativeCase> cases = {
        make("cube-empty", settings(0) + course(), 0),
        make("cube-wall", settings(0) + course(wall()), 0),
        [] {
            auto borderline = make("cube-triple-spike", settings(0) + course(spikes()), 0);
            borderline.maxWallMs = 30000; // Solve time is borderline on slower hosts.
            return borderline;
        }(),
        make("ship-straight-fly", settings(1) + course(shipCorridor()), 1),
        make("ball-gravity", settings(2) + course(spikes()), 2),
        make("ufo-timing", settings(3) + course(shipCorridor()), 3),
        make("wave-corridor", settings(4) + course(shipCorridor()), 4),
        make("robot-wall", settings(5) + course(wall()), 5),
        make("spider-wall", settings(6) + course(wall()), 6),
        make("swing-wall", settings(7) + course(wall()), 7),
        make("yellow-orb", settings(0) + course(object(36, 240, 105) + wall()), 0),
        make("blue-orb", settings(0) + course(object(84, 240, 105) + wall()), 0),
        make("pink-orb", settings(0) + course(object(141, 240, 105) + wall()), 0),
        make("green-orb", settings(0) + course(object(1022, 240, 105) + wall()), 0),
        make("black-orb", settings(0) + course(object(1330, 240, 105) + wall()), 0),
        make("red-orb", settings(0) + course(object(1333, 240, 105) + wall()), 0),
        make("yellow-pad", settings(0) + course(object(35, 240, 105) + wall()), 0),
        make("blue-pad", settings(0) + course(object(67, 240, 105) + wall()), 0),
        make("pink-pad", settings(0) + course(object(140, 240, 105) + wall()), 0),
        make("ball-blue-pad", settings(2) + course(object(67, 240, 105) + spikes()), 2),
        // Nightmare 14.9% pattern: the yellow pad must be avoided, not pressed.
        // Flip gravity before it and cross the spikes on the platform underside.
        make("ball-pad-avoid", settings(2) + course(
            object(35, 240, 105) + spikes() + object(1, 450, 225) +
            object(1, 480, 225) + object(1, 510, 225)), 2),
        // Exact Nightmare 14.9% layout: pad on the block's underside, a spike
        // ceiling above it and a spike floor below. Touching the pad is fatal.
        make("nightmare-pad", settings(2) + course(
            object(1, 240, 195) + object(35, 240, 178) +
            object(39, 240, 234) + object(39, 270, 234) + object(39, 300, 234) +
            object(39, 240, 6) + object(39, 270, 6) + object(39, 300, 6)), 2),
        // Nightmare 9.8% pattern: an upside-down ball leaves the ceiling and
        // rises into small spikes unless it flips on the last grounded ticks.
        make("nightmare-ceiling-edge", settings(2, true) + course(
            object(1, 90, 315) + object(1, 120, 315) + object(1, 150, 315) +
            object(1, 180, 315) + object(1, 210, 315) + object(1, 240, 315) +
            object(1, 270, 315) + object(35, 240, 298) + object(35, 270, 298) +
            object(39, 300, 324) + object(39, 330, 324) + object(39, 360, 324)), 2),
        // Nightmare 43.45% pattern: an upside-down ball leaves the ceiling,
        // meets the orb and must clear a native solid-ID-5 wall.
        // Coordinates are native GD coordinates (the downloaded raw level is
        // shifted by +90 Y here); gd-sim does not model object ID 5.
        make("nightmare-43-solid-wall", settings(2, true) + course(
            object(1, 90, 495) + object(1, 120, 495) + object(1, 150, 495) +
            object(1, 180, 495) + object(1, 210, 495) + object(1, 240, 495) +
            object(36, 240, 405) + object(154, 240, 405) +
            object(1, 360, 225) + object(5, 360, 255) +
            object(7, 360, 285, -90) + object(5, 360, 315) +
            object(16, 360, 314) + object(5, 360, 345) + object(5, 360, 375) +
            object(5, 360, 405) + object(5, 360, 435) +
            object(39, 360, 444, -180) + object(1, 360, 465) +
            object(1, 360, 495) + object(10, 390, 405, -90)), 2),
        make("gravity-portal", settings(0) + course(object(11, 240, 105) + object(8, 450, 285)), 0),
        make("mini-portal", settings(0) + course(object(101, 240, 105) + wall()), 0),
        make("speed-portal", settings(0) + course(object(202, 240, 105) + spikes()), 0),
        make("shared-dual", settings(0, false, false, true) + course(spikes()), 0),
        make("independent-dual", settings(0, false, false, true, true) + course(spikes()), 0, false, true),
        make("platformer-wall", settings(0, false, false, false, false, true) + wall() + object(3600, 900, 105), 0, true),
        [] {
            // Deterministic negative control: the finish is far beyond the
            // route-tick budget, so no search strategy can report completion.
            NativeCase negative = make("unsolvable-budget",
                settings(0) + course(object(1, 100000, 105)), 0);
            negative.expectSolution = false;
            negative.maxRunTicks = 3000;
            negative.maxSimTicks = 20000;
            negative.maxWallMs = 2000;
            return negative;
        }(),
    };
    return cases;
}

} // namespace pilot
