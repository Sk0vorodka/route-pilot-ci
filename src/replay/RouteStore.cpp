#include "RouteStore.hpp"
#include "game/GameSession.hpp"
#include "game/RouteCursor.hpp"

#include <Geode/Geode.hpp>
#include <Geode/binding/GameManager.hpp>
#include <fstream>
#include <iomanip>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#endif

using namespace geode::prelude;

namespace pilot {
namespace {
    std::filesystem::path routePath(GJGameLevel* level) {
        // Geode 6 returns asp::fs::Path. Its native() string is the raw OS
        // form (wide on Windows), which std::filesystem::path accepts
        // directly; toStdPath is only declared here, not defined.
        return std::filesystem::path(Mod::get()->getSaveDir().native()) /
            (levelFingerprint(level) + ".route.json");
    }
}

std::string levelFingerprint(GJGameLevel* level) {
    // This identifies stale cache entries, it is not an authenticity signature.
    std::uint64_t hash = 14695981039346656037ull;
    auto add = [&](std::string const& text) {
        for (unsigned char ch : text) { hash ^= ch; hash *= 1099511628211ull; }
        hash ^= 0xff;
        hash *= 1099511628211ull;
    };
    add("GD2.2091/Geode6.0.0/RoutePilot2/240");
    add(NativeRoutePolicy);
    // Input-step settings change the native physics and input timing, so a
    // route is only valid for the settings it was studied with.
    auto manager = GameManager::get();
    add(std::to_string(manager && manager->getGameVariable("0177")));
    add(std::to_string(manager && manager->getGameVariable("0176")));
    add(level->m_levelString);
    add(std::to_string(level->m_levelVersion));
    add(std::to_string(level->m_audioTrack));
    add(std::to_string(level->m_songID));
    add(std::to_string(level->m_twoPlayerMode));
    add(std::to_string(level->m_lowDetailMode));
    add(std::to_string(level->m_lowDetailModeToggled));
    std::ostringstream out;
    out << std::hex << std::setw(16) << std::setfill('0') << hash;
    return out.str();
}

std::optional<SavedRoute> loadRoute(GJGameLevel* level) {
    if (!Mod::get()->getSettingValue<bool>("cache-routes")) return {};
    try {
        auto path = routePath(level);
        std::error_code ec;
        auto size = std::filesystem::file_size(path, ec);
        if (ec || size > 16 * 1024 * 1024) return {};
        std::ifstream stream(path, std::ios::binary);
        std::string data((std::istreambuf_iterator<char>(stream)), {});
        auto parsed = matjson::parse(data);
        if (!parsed) return {};
        auto const& json = parsed.unwrap();
        if (json["format"].asInt().unwrapOr(0) != NativeRouteFormat ||
            json["policy"].asString().unwrapOr("") != NativeRoutePolicy ||
            json["fingerprint"].asString().unwrapOr("") != levelFingerprint(level) ||
            json["tick-rate"].asInt().unwrapOr(0) != 240) return {};
        auto actions = json["actions"].asArray();
        if (!actions || actions.unwrap().size() > 144000) return {};
        SavedRoute route;
        route.fingerprint = levelFingerprint(level);
        auto seed = json["seed"].asString();
        if (!seed) return {};
        route.seed = std::stoull(seed.unwrap());
        if (!route.seed) return {};
        for (auto const& item : actions.unwrap()) {
            auto mask = item["mask"].asInt().unwrapOr(-1);
            auto ticks = item["ticks"].asInt().unwrapOr(0);
            if (mask < 0 || mask > 63 || ticks <= 0 || ticks > 144000) return {};
            if ((mask & 6) == 6 || (mask & 48) == 48) return {};
            route.ticks += static_cast<std::uint64_t>(ticks);
            if (route.ticks > 240ull * 60 * 30) return {};
            route.actions.push_back({static_cast<std::uint8_t>(mask), static_cast<std::uint32_t>(ticks)});
        }
        if (route.actions.empty()) return {};
        return route;
    } catch (std::exception const& error) {
        log::warn("Route cache could not be read: {}", error.what());
        return {};
    }
}

bool saveRoute(GJGameLevel* level, SavedRoute const& route) {
    if (!Mod::get()->getSettingValue<bool>("cache-routes")) return true;
    try {
        auto json = matjson::Value::object();
        json["format"] = NativeRouteFormat;
        json["policy"] = NativeRoutePolicy;
        json["fingerprint"] = levelFingerprint(level);
        json["tick-rate"] = 240;
        json["seed"] = std::to_string(route.seed);
        auto actions = matjson::Value::array();
        for (auto const& action : route.actions) {
            auto entry = matjson::Value::object();
            entry["mask"] = static_cast<int>(action.mask);
            entry["ticks"] = action.ticks;
            actions.push(entry);
        }
        json["actions"] = actions;
        auto path = routePath(level);
        auto temporary = path;
        temporary += ".tmp";
        // Geode does not create the per-mod save directory by itself.
        std::error_code directoryError;
        std::filesystem::create_directories(path.parent_path(), directoryError);
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        stream << json.dump();
        stream.close();
        if (!stream) return false;
#ifdef _WIN32
        // Replace the previous cache atomically; never leave a crash window
        // where the old route has already been removed but the new one is absent.
        return MoveFileExW(temporary.c_str(), path.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
        std::error_code ec;
        std::filesystem::rename(temporary, path, ec);
        if (ec) {
            std::filesystem::remove(path, ec);
            ec.clear();
            std::filesystem::rename(temporary, path, ec);
        }
        return !ec;
#endif
    } catch (std::exception const& error) {
        log::warn("Route cache could not be saved: {}", error.what());
        return false;
    }
}

void forgetRoute(GJGameLevel* level) {
    std::error_code ec;
    std::filesystem::remove(routePath(level), ec);
}

} // namespace pilot
