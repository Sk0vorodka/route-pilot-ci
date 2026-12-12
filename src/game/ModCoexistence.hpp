#pragma once

#include <Geode/Geode.hpp>

#include <vector>

namespace pilot {

/// Mods that hook the same gameplay functions Route Pilot drives would run
/// inside its hidden simulation, where they expect the real level. While a
/// suspension exists their hooks are disabled and they are enabled again when
/// the last one is destroyed.
///
/// Only hooks that are already enabled are touched. If the game dies while
/// they are off, they stay off until the next launch, which the log reports.
class HookSuspension {
public:
    HookSuspension();
    ~HookSuspension();
    HookSuspension(HookSuspension const&) = delete;
    HookSuspension& operator=(HookSuspension const&) = delete;
};

namespace coexistence_detail {
    inline int& suspensionCount() {
        static auto* count = new int(0);
        return *count;
    }

    inline std::vector<geode::Hook*>& suspendedHooks() {
        static auto* hooks = new std::vector<geode::Hook*>;
        return *hooks;
    }
}

inline HookSuspension::HookSuspension() {
    if (coexistence_detail::suspensionCount()++ > 0) return;

    auto globed = geode::Loader::get()->getLoadedMod("dankmeme.globed2");
    if (!globed) return;

    auto& suspended = coexistence_detail::suspendedHooks();
    for (auto* hook : globed->getHooks()) {
        if (!hook || !hook->isEnabled()) continue;
        if (hook->disable().isOk()) {
            suspended.push_back(hook);
        } else {
            geode::log::warn("Could not disable the Globed hook '{}'", hook->getDisplayName());
        }
    }
    geode::log::info("Suspended {} Globed hook(s) for the hidden simulation", suspended.size());
}

inline HookSuspension::~HookSuspension() {
    if (--coexistence_detail::suspensionCount() > 0) return;

    auto& suspended = coexistence_detail::suspendedHooks();
    std::size_t restored = 0;
    for (auto* hook : suspended) {
        if (hook->enable().isOk()) ++restored;
    }
    if (!suspended.empty()) {
        geode::log::info("Restored {} of {} Globed hook(s)", restored, suspended.size());
    }
    suspended.clear();
}

} // namespace pilot
