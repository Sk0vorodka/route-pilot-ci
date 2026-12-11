cmake_minimum_required(VERSION 3.25)
project(RoutePilot VERSION 0.10.22 LANGUAGES CXX)

option(PILOT_TESTS_ONLY "Build the standalone search tests without the Geode SDK" OFF)

add_library(pilot-search STATIC src/core/Search.cpp)
target_include_directories(pilot-search PUBLIC src)
target_compile_features(pilot-search PUBLIC cxx_std_20)
if(WIN32)
    target_compile_definitions(pilot-search PUBLIC _HAS_ITERATOR_DEBUGGING=0)
endif()

include(CTest)
if(BUILD_TESTING OR PILOT_TESTS_ONLY)
    add_executable(pilot-search-tests tests/SearchTests.cpp)
    target_link_libraries(pilot-search-tests PRIVATE pilot-search)
    add_test(NAME pilot-search COMMAND pilot-search-tests)
    add_executable(pilot-route-cursor-tests tests/RouteCursorTests.cpp)
    target_link_libraries(pilot-route-cursor-tests PRIVATE pilot-search)
    add_test(NAME pilot-route-cursor COMMAND pilot-route-cursor-tests)
    add_executable(pilot-automation-policy-tests tests/AutomationPolicyTests.cpp)
    target_link_libraries(pilot-automation-policy-tests PRIVATE pilot-search)
    add_test(NAME pilot-automation-policy COMMAND pilot-automation-policy-tests)

    file(GLOB PILOT_GD_SIM_SOURCES CONFIGURE_DEPENDS
        sim/gd-sim/src/*.cpp sim/gd-sim/src/Objects/*.cpp)
    add_library(pilot-gd-sim STATIC ${PILOT_GD_SIM_SOURCES})
    target_include_directories(pilot-gd-sim PUBLIC sim/gd-sim/include)
    target_compile_features(pilot-gd-sim PUBLIC cxx_std_20)
    add_executable(pilot-gd-search-tests tests/GdSimSearchTests.cpp)
    target_link_libraries(pilot-gd-search-tests PRIVATE pilot-search pilot-gd-sim)
    target_compile_definitions(pilot-gd-search-tests PRIVATE PILOT_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    add_test(NAME pilot-gd-search COMMAND pilot-gd-search-tests)
    add_executable(pilot-gd-physics-tests tests/GdSimPhysicsTests.cpp)
    target_link_libraries(pilot-gd-physics-tests PRIVATE pilot-search pilot-gd-sim)
    add_test(NAME pilot-gd-physics COMMAND pilot-gd-physics-tests)
endif()

if(PILOT_TESTS_ONLY)
    return()
endif()

if(NOT DEFINED GEODE_SDK)
    set(GEODE_SDK "$ENV{GEODE_SDK}")
endif()
if(NOT EXISTS "${GEODE_SDK}/CMakeLists.txt")
    message(FATAL_ERROR "Set GEODE_SDK to the Geode 6.0.0 SDK directory")
endif()
set(GEODE_DONT_INSTALL_MODS ON CACHE BOOL "" FORCE)
add_subdirectory("${GEODE_SDK}" "${CMAKE_BINARY_DIR}/geode-sdk")

add_library(RoutePilot SHARED
    src/main.cpp
    src/game/GameSession.cpp
    src/game/Autopilot.cpp
    src/game/DebugOverlay.cpp
    src/game/Hooks.cpp
    src/replay/RouteStore.cpp
    src/replay/ReplayLayer.cpp
    src/ui/SolverPopup.cpp
    src/validation/NativeCases.cpp
    src/validation/SelfTestPopup.cpp
)
target_compile_features(RoutePilot PRIVATE cxx_std_23)
target_include_directories(RoutePilot PRIVATE src)
# setup_geode_mod links geode-sdk with the plain signature, so this must
# stay plain too: CMake forbids mixing keyword and plain usage per target.
target_link_libraries(RoutePilot pilot-search)
if(MSVC)
    target_compile_options(RoutePilot PRIVATE /W4 /permissive- /utf-8)
endif()
setup_geode_mod(RoutePilot DONT_INSTALL)
