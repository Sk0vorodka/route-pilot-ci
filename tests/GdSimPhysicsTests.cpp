#include "GdSimHarness.hpp"
#include <Orb.hpp>

#include <array>
#include <iostream>
#include <string>

using namespace gd_sim_test;

namespace {
Level makeLevel(std::string const& objects, std::string const& settings = "kA4,0;") {
    return Level(settings + objects);
}

Player& step(Level& level, bool pressed = false) {
    return level.runFrame(pressed);
}

void orbTests() {
    struct Case { int id; bool positive; bool flips; };
    const std::array cases{
        Case{36, true, false}, Case{84, false, true}, Case{141, true, false},
        Case{1022, true, true}, Case{1330, false, false}, Case{1333, true, false},
    };
    for (auto const& test : cases) {
        const auto objects = test.id == 1330
            ? object(31, 0, 105) + object(test.id, 0, 105)
            : object(test.id, 0, 0);
        auto level = makeLevel(objects);
        auto& player = step(level, true);
        CHECK(!player.dead);
        CHECK(player.usedEffects.contains(0));
        if (test.id == 1330) {
            auto orb = dynamic_cast<Orb const*>(level.sections[0][0].operator->());
            CHECK(orb != nullptr);
            std::cout << "Black orb type " << static_cast<int>(orb->type)
                      << " buffer " << player.buffer << " used " << player.usedEffects.size() << '\n';
        }
        std::cout << "Orb " << test.id << " velocity " << player.velocity
                  << " flipped " << player.upsideDown << '\n';
        if (test.positive) CHECK(player.velocity > 0);
        else CHECK(player.velocity < 0);
        CHECK(player.upsideDown == test.flips);
        if (test.id == 1330) CHECK(near(player.velocity, -810, 30.0));
    }
    std::cout << "Orb impulse/gravity cases passed\n";
}

void padTests() {
    auto yellow = makeLevel(object(35, 0, 0));
    auto& yellowPlayer = step(yellow);
    CHECK(yellowPlayer.velocity > 0 && !yellowPlayer.dead);
    auto pink = makeLevel(object(140, 0, 0));
    auto& pinkPlayer = step(pink);
    CHECK(pinkPlayer.velocity > 0 && pinkPlayer.velocity < yellowPlayer.velocity);
    auto blue = makeLevel(object(67, 0, 0));
    auto& bluePlayer = step(blue);
    CHECK(bluePlayer.velocity < 0 && bluePlayer.upsideDown);
    auto red = makeLevel(object(1332, 0, 0));
    CHECK(red.objectCount == 0); // Present in Pad.cpp, absent from Object::create.
    std::cout << "Pad impulse and unsupported-red-pad cases passed\n";
}

void portalTests() {
    struct VehicleCase { int id; VehicleType type; };
    const std::array vehicles{
        VehicleCase{12, VehicleType::Cube}, VehicleCase{13, VehicleType::Ship},
        VehicleCase{47, VehicleType::Ball}, VehicleCase{111, VehicleType::Ufo},
        VehicleCase{660, VehicleType::Wave},
    };
    for (auto const& test : vehicles) {
        auto level = makeLevel(object(test.id, 0, 0));
        auto& player = step(level);
        CHECK(player.vehicle.type == test.type);
    }

    auto gravity = makeLevel(object(11, 0, 0));
    CHECK(step(gravity).upsideDown);
    auto normalGravity = makeLevel(object(10, 0, 0), "kA11,1;");
    CHECK(!step(normalGravity).upsideDown);
    auto mini = makeLevel(object(101, 0, 0));
    auto& miniPlayer = step(mini);
    CHECK(miniPlayer.small && miniPlayer.size.x < 30);
    auto normalSize = makeLevel(object(99, 0, 0), "kA3,1;");
    CHECK(!step(normalSize).small);

    struct SpeedCase { int id; int speed; };
    const std::array speeds{SpeedCase{200, 0}, SpeedCase{201, 1}, SpeedCase{202, 2},
                            SpeedCase{203, 3}, SpeedCase{1334, 4}};
    for (auto const& test : speeds) {
        auto sim = makeLevel(object(test.id, 0, 0));
        CHECK(step(sim).speed == test.speed);
    }
    std::cout << "Vehicle/gravity/size/speed portal cases passed\n";
}

void collisionTests() {
    auto spike = makeLevel(object(8, 30, 0));
    for (int i = 0; i < 10 && !spike.gameStates.back().dead; ++i) step(spike);
    CHECK(spike.gameStates.back().dead);
    auto nearSpike = makeLevel(object(8, 1000, 0));
    for (int i = 0; i < 10; ++i) step(nearSpike);
    CHECK(!nearSpike.gameStates.back().dead);

    auto saw = makeLevel(object(88, 30, 0));
    for (int i = 0; i < 10 && !saw.gameStates.back().dead; ++i) step(saw);
    CHECK(saw.gameStates.back().dead);
    auto nearSaw = makeLevel(object(88, 1000, 0));
    for (int i = 0; i < 10; ++i) step(nearSaw);
    CHECK(!nearSaw.gameStates.back().dead);

    auto breakable = makeLevel(object(143, 30, 0));
    for (int i = 0; i < 10 && !breakable.gameStates.back().dead; ++i) step(breakable);
    CHECK(!breakable.gameStates.back().dead);
    CHECK(breakable.gameStates.back().usedEffects.contains(0));
    auto ordinary = makeLevel(object(1, 30, 0));
    for (int i = 0; i < 10 && !ordinary.gameStates.back().dead; ++i) step(ordinary);
    CHECK(ordinary.gameStates.back().dead);
    std::cout << "Hazard/saw/breakable collision cases passed\n";
}

void rotationAndScaleTests() {
    auto scaled = makeLevel(object(1, 30, 0, "32,2.0"));
    for (int i = 0; i < 10 && !scaled.gameStates.back().dead; ++i) step(scaled);
    CHECK(scaled.gameStates.back().dead);
    auto rotated = makeLevel(object(1, 30, 0, "6,90"));
    for (int i = 0; i < 10 && !rotated.gameStates.back().dead; ++i) step(rotated);
    CHECK(rotated.gameStates.back().dead);
    std::cout << "Rotation/scale collision cases passed\n";
}
}

int main() {
    orbTests();
    padTests();
    portalTests();
    collisionTests();
    rotationAndScaleTests();
    std::cout << "All Route Pilot gd-sim physics tests passed\n";
}
